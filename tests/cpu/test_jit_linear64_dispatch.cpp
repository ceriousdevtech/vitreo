// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Linear64 helper-table publication, crash breadcrumbs and the native CALL
// landing pad and its memo. Split from test_jit_linear.cpp; shared fixtures and
// matchers live in jit_linear_fixture.hpp.

#include <string>
#include "jit_linear_fixture.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"
#include "core/cpu/jit/translation_store.hpp"

#include <limits>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

// Execute a block compiled elsewhere after the consumer has already observed
// an earlier helper generation. Run this test alone to start with empty tables.
TEST_F(JitLinear64Test, PublishesHelpersCreatedAfterFirstExecution) {
    const std::vector<u8> nop{0x90};
    ASSERT_TRUE(m_memory->write_bytes(kCode64, nop.data(), nop.size()));
    auto* initial = m_jit->compile(build64(nop));
    ASSERT_NE(initial, nullptr);
    auto cpu = cpu64(kData64);
    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *initial, cpu), JitExecResult::Continue);

    JitCompiler producer(*m_memory);
    constexpr GuestAddr high = 0x00007FFA10000000ull;
    ASSERT_TRUE(m_memory->map_region(high, 0x4000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(high, 0x1122334455667788ull));
    const std::vector<u8> load{0x48, 0x8B, 0x03}; // MOV RAX,[RBX]
    auto body = build64(load);
    body.start_addr += 0x200;
    ASSERT_TRUE(m_memory->write_bytes(body.start_addr, load.data(), load.size()));
    auto* shared = producer.compile(body);
    ASSERT_NE(shared, nullptr);
    for (int repeat = 0; repeat < 3; ++repeat) {
        cpu = cpu64(high);
        cpu.rip = body.start_addr;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *shared, cpu), JitExecResult::Continue);
        EXPECT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.get64(EAX), 0x1122334455667788ull);
    }
    ASSERT_TRUE(m_memory->protect_region(high, 0x4000, MemoryProtection::None));
    cpu = cpu64(high);
    cpu.rip = body.start_addr;
    (void)test::execute_like_dispatcher(*m_jit, *shared, cpu);
    EXPECT_TRUE(cpu.pending_raise.active);
}

TEST_F(JitLinear64Test, CrashBreadcrumbsBelongToExecutingThread) {
    const std::vector<u8> code{0x90};
    CompiledBlock* blocks[2]{};
    for (int i = 0; i < 2; ++i) {
        auto body = build64(code);
        body.start_addr += static_cast<u64>(i) * 0x200;
        ASSERT_TRUE(m_memory->write_bytes(body.start_addr, code.data(), code.size()));
        blocks[i] = m_jit->compile(body);
        ASSERT_NE(blocks[i], nullptr);
    }
    const u64 caller_record = jit_crash_breadcrumbs.last_block_addr;
    std::atomic<int> finished{0};
    bool pristine[2]{};
    u64 last_block[2]{};
    u32 last_sp[2]{};
    JitExecResult results[2]{};
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; ++i) {
        threads.emplace_back([&, i] {
            pristine[i] = jit_crash_breadcrumbs.last_block_addr == 0;
            JitCompiler consumer(*m_memory);
            auto cpu = cpu64(kData64);
            cpu.rip = blocks[i]->guest_addr;
            cpu.gpr.set64(ESP, kData64 + static_cast<u64>(i) * 0x100);
            results[i] = consumer.execute(*blocks[i], cpu);
            finished.fetch_add(1, std::memory_order_release);
            while (finished.load(std::memory_order_acquire) != 2)
                std::this_thread::yield();
            last_block[i] = jit_crash_breadcrumbs.last_block_addr;
            last_sp[i] = jit_crash_breadcrumbs.guest_esp;
        });
    }
    for (auto& thread : threads) thread.join();
    for (int i = 0; i < 2; ++i) {
        EXPECT_TRUE(pristine[i]);
        EXPECT_EQ(results[i], JitExecResult::Continue);
        EXPECT_EQ(last_block[i], blocks[i]->guest_addr);
        EXPECT_EQ(last_sp[i], static_cast<u32>(kData64 + i * 0x100));
    }
    EXPECT_EQ(jit_crash_breadcrumbs.last_block_addr, caller_record);
}

TEST_F(JitLinear64Test, DISABLED_HelperPublicationBenchmark) {
    const std::vector<u8> code{0x90};
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    auto* block = m_jit->compile(build64(code));
    ASSERT_NE(block, nullptr);
    constexpr int threads = 12;
    constexpr int iterations = 2000000;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> invalid_workers{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < threads; ++i) {
        workers.emplace_back([&] {
            JitCompiler consumer(*m_memory);
            auto cpu = cpu64(kData64);
            ready.fetch_add(1);
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            bool valid = true;
            for (int n = 0; n < iterations; ++n) {
                cpu.rip = kCode64;
                const auto result = consumer.execute(*block, cpu);
                valid &= result == JitExecResult::Continue &&
                         cpu.rip == kCode64 + code.size();
            }
            if (!valid) invalid_workers.fetch_add(1);
        });
    }
    while (ready.load() != threads) std::this_thread::yield();
    const auto start = std::chrono::steady_clock::now();
    go.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start).count();
    EXPECT_EQ(invalid_workers.load(), 0);
    std::printf("HELPER_BENCH seconds=%.6f executions=%d ns_per_execution=%.3f\n",
                seconds, threads * iterations,
                seconds * 1e9 / (threads * iterations));
}

TEST_F(JitLinear64Test, LoadedAccumulatorSurvivesLockedCompareExchange) {
    // Intel SDM CMPXCHG: a successful exchange preserves the old EAX.
    // Include the linear memory load and a separate successor TEST block.
    const std::vector<u8> code{
        0x41, 0x8B, 0x06,                    // mov eax,[r14]
        0x89, 0xC1, 0x83, 0xE1, 0xFE,       // mov ecx,eax; and ecx,-2
        0xF0, 0x41, 0x0F, 0xB1, 0x0E,       // lock cmpxchg [r14],ecx
        0x75, 0xF4};                         // jne retry at mov ecx,eax
    const std::vector<u8> tail{0xA8, 0x01, 0x74, 0x02};
    auto block = build64(code);
    auto successor = build64(tail);
    successor.start_addr = kCode64 + code.size();
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()).is_ok());
    ASSERT_TRUE(m_memory->write_bytes(successor.start_addr, tail.data(), tail.size()).is_ok());
    auto* compiled = m_jit->compile(block);
    auto* next = m_jit->compile(successor);
    ASSERT_NE(compiled, nullptr);
    ASSERT_NE(next, nullptr);
    for (const u32 initial : {1u, 3u, 0x80000001u}) {
        SCOPED_TRACE(initial);
        ASSERT_TRUE(m_memory->write_u32(kData64, initial).is_ok());
        auto state = cpu64(kData64);
        state.gpr.set64(14, kData64);
        test::execute_like_dispatcher(*m_jit, *compiled, state);
        ASSERT_EQ(state.rip, successor.start_addr);
        EXPECT_EQ(state.gpr.get64(EAX), initial);
        EXPECT_EQ(m_memory->read_u32(kData64).value(), initial & ~1u);
        test::execute_like_dispatcher(*m_jit, *next, state);
        state.materialize_lazy_flags();
        EXPECT_FALSE(state.flags.zf());
        EXPECT_EQ(state.rip, successor.start_addr + tail.size());
    }
}

// Guest flags across a linear64 STORE, on both the inline path and the helper.
//
// `emit_linear64_store` contains no instruction that writes NZCV -- its guard
// is ORR/LSR/CBNZ plus an LDRB/CBNZ check byte and the store is STR/STLR -- so
// `linear64_store_is_nzcv_clean()` lets the inline MRS/STR + LDR/MSR pair go
// and `ColdMemStub::spill_nzcv` pays it only when the helper actually runs.
// Getting that wrong is a SILENT wrong-answer bug: a branch after a store
// simply reads the wrong flags.
//
// Deliberately in this fixture and not in JitX64InlineMemTest. That one never
// enables a linear reservation, so all of its stores take
// `emit_x64_region_store` -- the path this optimization intentionally does NOT
// touch -- and the same test there passes with the stub's restore deleted.
// It also compares GPRs and memory but not flags, so SETcc is what makes the
// flags observable at all.
TEST_F(JitLinear64Test, FlagsSurviveLinear64Store) {
    // cmp rbx,rcx ; mov [rax],edx ; setb r8b ; sete r9b
    const std::vector<u8> code = {
        0x48, 0x39, 0xCB,
        0x89, 0x10,
        0x41, 0x0F, 0x92, 0xC0,
        0x41, 0x0F, 0x94, 0xC1,
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    BasicBlock block = build64(code);
    CompiledBlock* compiled = m_jit->compile(block);
    ASSERT_NE(compiled, nullptr);

    // Run the same store twice: once on an unmarked page, where the inline
    // NZCV-clean path is used, and once with a live MEM_WRITE_WATCH
    // allocation over it, which is what forces a linear64 store onto the
    // checked helper (ColdMemStub::watch_branch_pos).
    //
    // Only the second arm has teeth -- the inline path preserves NZCV by
    // construction and so cannot detect a stub that forgets to restore.
    // Verified by deleting the stub's MRS/STR and watching this go red.
    //
    // The two arms use the same ADDRESS rather than two addresses on one
    // page: kData64 maps exactly one 16 KiB host page, and the check byte has
    // host-page granularity, so any second address here would be marked too.
    const GuestAddr dest = kData64 + 0x40;
    for (const bool watched : {false, true}) {
        if (watched) m_memory->linear_watch_range_retain(kData64, 0x4000);
        for (const auto& pair : {std::pair<u64, u64>{1, 2},
                                 std::pair<u64, u64>{2, 2},
                                 std::pair<u64, u64>{3, 2}}) {
            const auto seed = [&](CpuState& c) {
                c.init_long_mode();
                c.rip = kCode64;
                c.gpr.set64(0, dest);          // RAX
                c.gpr.set64(3, pair.first);    // RBX
                c.gpr.set64(1, pair.second);   // RCX
                c.gpr.set64(2, 0xA5A5A5A5u);   // RDX
            };

            CpuState oracle;
            seed(oracle);
            {
                Interpreter interp(oracle, *m_memory);
                for (u32 i = 0; i < block.instruction_count; ++i) {
                    ASSERT_EQ(interp.step(), ExecResult::Continue);
                }
            }
            oracle.materialize_lazy_flags();

            CpuState jit_cpu;
            seed(jit_cpu);
            (void)test::execute_like_dispatcher(*m_jit, *compiled, jit_cpu);
            jit_cpu.materialize_lazy_flags();

            EXPECT_FALSE(jit_cpu.pending_raise.active);
            // R8 = below, R9 = equal: a lost CF and a lost ZF are both caught.
            EXPECT_EQ(jit_cpu.gpr.get64(8), oracle.gpr.get64(8))
                << "CF lost across a store (watched=" << watched << ", "
                << pair.first << " vs " << pair.second << ")";
            EXPECT_EQ(jit_cpu.gpr.get64(9), oracle.gpr.get64(9))
                << "ZF lost across a store (watched=" << watched << ")";
            EXPECT_EQ(jit_cpu.flags.rflags, oracle.flags.rflags)
                << "EFLAGS diverged, watched=" << watched;
        }
        if (watched) m_memory->linear_watch_range_release(kData64, 0x4000);
    }
}

// A standard-pin x64 block's dispatcher entry (LR push, shared pin load) is
// done by execute(), so the block starts at its linked entry; with
// VITREO_JIT_DISPATCH_ENTRY_FRAME=0 it carries the three words itself. Both
// run the block from the same pins and leave through the same LR frame,
// with the guest's NZCV handed in intact.
TEST_F(JitLinear64Test, DispatcherFramesBlocksThatStartAtTheirLinkedEntry) {
    // mov rax,[rbx] ; adc rax,rcx  -- reads the pins, memory, and the carry.
    const std::vector<u8> code = {0x48, 0x8B, 0x03, 0x48, 0x11, 0xC8};
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    ASSERT_TRUE(m_memory->write_u64(kData64, 40));
    // Two compiles of one block under different switches: no memo adoption.
    struct MemoOff {
        bool was = JitCompileMemo::s_compiled_memo_enabled.exchange(false);
        ~MemoOff() { JitCompileMemo::s_compiled_memo_enabled.store(was); }
    } memo_off;
    for (const bool framed : {true, false}) {
        SCOPED_TRACE(framed);
        ScopedEnvironmentFlag frame("VITREO_JIT_DISPATCH_ENTRY_FRAME", framed ? "1" : "0");
        JitCompiler jit(*m_memory);
        CompiledBlock* compiled = jit.compile(build64(code));
        ASSERT_NE(compiled, nullptr);
        const auto* words = static_cast<const u32*>(compiled->code);
        if (framed) {
            EXPECT_EQ(compiled->link_code_offset, 0u);
            EXPECT_NE(words[0], 0xF81F0FFEu) << "the block still pushes its LR";
        } else {
            EXPECT_EQ(compiled->link_code_offset, 3 * sizeof(u32));
            EXPECT_EQ(words[0], 0xF81F0FFEu);
        }
        for (const bool carry : {false, true}) {
            auto cpu = cpu64(kData64);
            cpu.gpr.set64(1, 1);  // RCX
            cpu.flags.set_cf(carry);
            ASSERT_EQ(test::execute_like_dispatcher(jit, *compiled, cpu),
                      JitExecResult::Continue);
            EXPECT_EQ(cpu.gpr.get64(0), carry ? 42u : 41u);
            EXPECT_EQ(cpu.gpr.get64(3), kData64);
            EXPECT_EQ(cpu.rip, kCode64 + code.size());
        }
    }
}

// A block a native CALL can enter -- translation-image code -- keeps its
// dispatcher framing (it starts at its linked entry) and carries its landing
// pad as a cold arm: check the native floor, push one continuation frame
// {X30, -, guest return RIP, JitContext tag}, then B to the linked entry.
TEST_F(JitLinear64Test, NativeCallLandingPadPushesOneFrameThenJoinsLinkEntry) {
    if (const char* v = std::getenv("VITREO_JIT_SHADOW_RET"); v != nullptr && std::string(v) != "0") {
        GTEST_SKIP() << "shape test for the host-stack landing pad (VITREO_JIT_SHADOW_RET forced)";
    }
    ScopedEnvironmentFlag host_stack_form("VITREO_JIT_SHADOW_RET", "0");
    ScopedEnvironmentFlag native_callret(
        "VITREO_JIT_NATIVE_CALLRET", "1");
    const std::vector<u8> code = {
        0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax,1
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    BasicBlock block = build64(code);
    JitCompiler builder(*m_memory);
    StoredEmission em;
    ASSERT_TRUE(builder.compile_for_image(block, em)) << builder.m_image_decline;
    ASSERT_NE(em.call_entry_pos, std::numeric_limits<u32>::max());
    const usize pad = em.call_entry_pos;
    ASSERT_LT(pad + 5, em.words.size());
    if (em.hot_end_pos != 0) {
        EXPECT_GE(pad, em.hot_end_pos) << "the landing pad is cold";
    }
    const auto& w = em.words;
    EXPECT_EQ(w[pad + 0], arm64::ldr_x_uoff(3, REG_JIT_CTX,
                                            JIT_CTX_OFF_NATIVE_SP_FLOOR >> 3));
    EXPECT_EQ(w[pad + 1], arm64::sub_x_sp_reg(3, 3));
    EXPECT_EQ(w[pad + 2], arm64::tbnz(3, 63, 3 * sizeof(u32)))
        << "below the floor the pad must enter without a frame";
    EXPECT_EQ(w[pad + 3], 0xA9BE7FFEu)  // STP X30,XZR,[SP,#-32]!
        << "the frame keeps [SP+8] free for the block NZCV spill slot";
    EXPECT_EQ(w[pad + 4], arm64::stp_x_off(
                              REG_CALL_TMP, REG_JIT_CTX, 31,
                              kNativeCallGuestRipOffset / sizeof(u64)))
        << "guest return RIP and the JitContext tag, for the RET check";
    const u32 b = w[pad + 5];
    ASSERT_EQ(b & 0xFC000000u, 0x14000000u) << "the pad ends in B";
    const i64 imm26 = static_cast<i64>(static_cast<i32>(b << 6) >> 6);
    EXPECT_EQ(static_cast<i64>(pad + 5) + imm26, static_cast<i64>(em.link_entry_pos))
        << "the pad joins the linked entry";
}

// A hardware fault two arena calls deep with native CALL/RET on: arena code
// pushes no continuation frames (native CALL/RET is translation images
// only), so the fault returns to the dispatcher exactly as the plain CALL
// chain does, every round. (Replaces the arena-native
// FaultUnderNativeCallFramesReturnsToTheDispatcher; frames discarded on a
// fault are TranslationStoreTest.ImageNativeFramesGoWithAChainThatLeavesMidCall.)
TEST_F(JitLinear64Test, ArenaFaultTwoCallsDeepReturnsToTheDispatcherWithoutFrames) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    ScopedEnvironmentFlag native_callret("VITREO_JIT_NATIVE_CALLRET", "1");
    struct LinkOn {
        LinkOn() { JitCompiler::enable_jit_link(); }
        ~LinkOn() { JitCompiler::disable_jit_link(); }
    } link_on;
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());

    auto publish = [&](GuestAddr address, std::vector<u8> code) {
        EXPECT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
        BasicBlock block = build64(code);
        block.start_addr = address;
        BasicBlock* cached = m_cache->insert(std::move(block));
        EXPECT_NE(cached, nullptr);
        CompiledBlock* compiled = jit.compile(*cached);
        EXPECT_NE(compiled, nullptr);
        jit.publish_compiled_block(*cached, *compiled);
        EXPECT_EQ(cached->compiled_call_code, nullptr) << "arena block with a landing pad";
        return compiled;
    };
    // +0x200: mov rax,[rbx] (rbx unmapped) ; ret
    publish(kCode64 + 0x200, {0x48, 0x8B, 0x03, 0xC3});
    publish(kCode64 + 0x105, {0xC3});                          // ret
    publish(kCode64 + 0x100, {0xE8, 0xFB, 0x00, 0x00, 0x00});  // call +0x200
    publish(kCode64 + 0x005, {0x48, 0x89, 0xC2});              // mov rdx,rax
    CompiledBlock* entry =
        publish(kCode64, {0xE8, 0xFB, 0x00, 0x00, 0x00});      // call +0x100

    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        CpuState cpu = cpu64(kUnmapped64);
        cpu.gpr.rsp = kData64 + 0x2000;
        EXPECT_EQ(test::execute_like_dispatcher(jit, *entry, cpu), JitExecResult::Continue);
        ASSERT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.pending_raise.args[1], kUnmapped64);
        EXPECT_EQ(cpu.rip, kCode64 + 0x200);
        EXPECT_EQ(cpu.gpr.rsp, kData64 + 0x2000 - 16);
        EXPECT_EQ(m_memory->read_u64(kData64 + 0x2000 - 8).value_or(0),
                  kCode64 + 0x005);
        EXPECT_EQ(m_memory->read_u64(kData64 + 0x2000 - 16).value_or(0),
                  kCode64 + 0x105);
    }
}

TEST_F(JitLinear64Test, NativeCallLandingPadGateOffAndMemoSeparatesGate) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    ScopedCompileMemoIsolation memo_isolation;
    ScopedEnvironmentFlag host_stack_form("VITREO_JIT_SHADOW_RET", "0");
    ScopedEnvironmentFlag native_callret(
        "VITREO_JIT_NATIVE_CALLRET", "0");
    const std::vector<u8> code = {
        0x48, 0x01, 0xC8, // add rax,rcx
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    BasicBlock block = build64(code);
    JitCompileMemo::enable_compile_memo();

    JitCompiler disabled_jit(*m_memory);
    CompiledBlock* disabled = disabled_jit.compile(block);
    ASSERT_NE(disabled, nullptr);
    EXPECT_EQ(disabled->call_code_offset, std::numeric_limits<u32>::max());
    EXPECT_EQ(disabled->call_entry(), nullptr);
    void* disabled_code = disabled->code;

    ScopedEnvironmentFlag enabled_flag(
        "VITREO_JIT_NATIVE_CALLRET", "1");
    JitCompiler enabled_jit(*m_memory);
    CompiledBlock* enabled = enabled_jit.compile(block);
    ASSERT_NE(enabled, nullptr);
    EXPECT_NE(enabled->code, disabled_code)
        << "native CALL/RET feature state shared a compile-memo entry";
    // Native CALL/RET is translation images only (native_callret_block):
    // an arena block carries no landing pad whatever VITREO_JIT_LINK_EDGES.
    EXPECT_EQ(enabled->call_entry(), nullptr)
        << "an arena block no native CALL can enter carries no pad";
}

// Memo reuse of an arena block with native CALL/RET on: the shared record
// carries no landing pad either (call_code_offset is the no-pad sentinel), and
// the reusing compiler serves the same code. (Replaces the arena-native
// NativeCallEntryMemoRoundTripPreservesPublishedOffset; an image block's pad
// survives adoption in TranslationStoreTest.ImageNativeCallRetRoundTrips.)
TEST_F(JitLinear64Test, ArenaMemoReuseCarriesNoLandingPad) {
    ScopedEnvironmentFlag arena_chain_off("VITREO_JIT_NATIVE_CALLRET_ARENA", "0");
    ScopedCompileMemoIsolation memo_isolation;
    ScopedEnvironmentFlag native_callret("VITREO_JIT_NATIVE_CALLRET", "1");
    const std::vector<u8> code = {
        0x48, 0x01, 0xC8, // add rax,rcx
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    BasicBlock block = build64(code);
    ASSERT_EQ(block.instruction_count, 1u);
    JitCompileMemo::enable_compile_memo();

    JitCompiler publisher(*m_memory);
    CompiledBlock* first = publisher.compile(block);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->call_entry(), nullptr);
    EXPECT_EQ(first->call_code_offset, std::numeric_limits<u32>::max());
    void* memo_code = first->code;

    JitCompiler consumer(*m_memory);
    CompiledBlock* reused = consumer.compile(block);
    ASSERT_NE(reused, nullptr);
    EXPECT_EQ(reused->code, memo_code)
        << "second compiler did not exercise the shared memo record";
    EXPECT_EQ(reused->call_entry(), nullptr);
    EXPECT_EQ(reused->call_code_offset, std::numeric_limits<u32>::max());
}

// Tier-up and cold-residency counters end a chain when they run out, by design.
struct CountersOff {
    CountersOff() {
        JitCompiler::set_ir_tier_threshold_for_test(
            static_cast<int>(JitCompiler::kMaxIrTierThreshold));
        JitCompiler::set_cold_residency_for_test(0);
    }
    ~CountersOff() {
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        JitCompiler::set_cold_residency_for_test(-1);
    }
};

}  // namespace

// VITREO_JIT_SHADOW_RSPIDX: the caller pushes {return RIP, BL + 4} into the
// guest-RSP indexed table before its BL (no landing pad: the call entry is the
// linked entry); a RET reads the entry for the slot it popped, clears it on a
// match and returns natively. Because entries are keyed by stack slot, a frame
// skipped by a longjmp/unwind does not desynchronise the outer return.
TEST_F(JitLinear64Test, ShadowRspIdxRoundTripAndSkippedFrame) {
    CountersOff counters_off;
    ScopedEnvironmentFlag native_callret("VITREO_JIT_NATIVE_CALLRET", "1");
    ScopedEnvironmentFlag arena("VITREO_JIT_NATIVE_CALLRET_ARENA", "1");
    ScopedEnvironmentFlag shadow("VITREO_JIT_SHADOW_RET", "1");
    ScopedEnvironmentFlag rspidx("VITREO_JIT_SHADOW_RSPIDX", "1");
    struct LinkOn {
        LinkOn() { JitCompiler::enable_jit_link(); }
        ~LinkOn() { JitCompiler::disable_jit_link(); }
    } link_on;
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel)) {
        GTEST_SKIP() << "CALL rel direct links are disabled";
    }
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    auto publish = [&](GuestAddr address, std::vector<u8> code) {
        EXPECT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
        BasicBlock block = build64(code);
        block.start_addr = address;
        BasicBlock* cached = m_cache->insert(std::move(block));
        EXPECT_NE(cached, nullptr);
        CompiledBlock* compiled = jit.compile(*cached);
        EXPECT_NE(compiled, nullptr);
        jit.publish_compiled_block(*cached, *compiled);
        EXPECT_EQ(compiled->call_entry(), compiled->link_entry())
            << "RSPIDX emits no landing pad";
        return compiled;
    };
    // Balanced: outer -> mid -> inner, both returns native.
    publish(kCode64 + 0x200, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});  // mov eax,7; ret
    publish(kCode64 + 0x105, {0xB8, 0x99, 0x00, 0x00, 0x00, 0xC3});  // mov eax,0x99; ret
    publish(kCode64 + 0x100, {0xE8, 0xFB, 0x00, 0x00, 0x00});        // call +0x200
    publish(kCode64 + 0x005, {0x48, 0x89, 0xC2});                    // mov rdx,rax
    CompiledBlock* outer =
        publish(kCode64, {0xE8, 0xFB, 0x00, 0x00, 0x00});            // call +0x100
    const u64 stack = kData64 + 0x2000;
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = stack;
        EXPECT_EQ(test::execute_like_dispatcher(jit, *outer, cpu),
                  JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.rax, 0x99u);
        EXPECT_EQ(cpu.gpr.rdx, 0x99u);
        EXPECT_EQ(cpu.gpr.rsp, stack);
        EXPECT_EQ(cpu.rip, kCode64 + 0x008);
        EXPECT_EQ(jit.shadow_tab_live_entries_for_test(), 0u)
            << "both returns consumed their CALL's entry";
    }
    // CompiledBlock pointers from compile() do not survive later compiles:
    // publish the second set only after the first one has run.
    // Skipped frame: inner2 drops mid2's return address and returns straight
    // to outer2's return site.
    publish(kCode64 + 0x300, {0xB8, 0x07, 0x00, 0x00, 0x00,          // mov eax,7
                              0x48, 0x83, 0xC4, 0x08, 0xC3});        // add rsp,8; ret
    publish(kCode64 + 0x505, {0xB8, 0x99, 0x00, 0x00, 0x00, 0xC3});  // skipped
    publish(kCode64 + 0x500, {0xE8, 0xFB, 0xFD, 0xFF, 0xFF});        // call +0x300
    publish(kCode64 + 0x405, {0x48, 0x89, 0xC2});                    // mov rdx,rax
    CompiledBlock* outer2 =
        publish(kCode64 + 0x400, {0xE8, 0xFB, 0x00, 0x00, 0x00});    // call +0x500
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = stack;
        EXPECT_EQ(test::execute_like_dispatcher(jit, *outer2, cpu),
                  JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.rax, 7u);
        EXPECT_EQ(cpu.gpr.rdx, 7u);
        EXPECT_EQ(cpu.gpr.rsp, stack);
        EXPECT_EQ(cpu.rip, kCode64 + 0x408);
        // outer2's entry was consumed by the (native) outer return; only the
        // skipped mid2 frame's entry is left, keyed by its own slot.
        EXPECT_EQ(jit.shadow_tab_live_entries_for_test(), 1u);
        EXPECT_EQ(jit.shadow_tab_entry_for_test(stack - 8).first,
                  kCode64 + 0x505);
        jit.invalidate_return_predictors_for_test();
        EXPECT_EQ(jit.shadow_tab_live_entries_for_test(), 0u);
    }
    // Every slot of the table, both ends included: the entry a CALL leaves is
    // where C++ looks for it, and no other one is written.
    for (u64 slot = 0; slot < kShadowTabEntries; ++slot) {
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = stack + slot * 8;
        ASSERT_EQ(test::execute_like_dispatcher(jit, *outer2, cpu), JitExecResult::Continue);
        ASSERT_EQ(cpu.gpr.rsp, stack + slot * 8);
        ASSERT_EQ(cpu.gpr.rdx, 7u);
        ASSERT_EQ(jit.shadow_tab_live_entries_for_test(), 1u) << "slot " << slot;
        ASSERT_EQ(jit.shadow_tab_entry_for_test(cpu.gpr.rsp - 8).first, kCode64 + 0x505);
        jit.invalidate_return_predictors_for_test();
    }
    // A return address the callee replaced is no match: RET goes there, and the
    // CALL's entry stays.
    publish(kCode64 + 0x800, {0xC7, 0x04, 0x24, 0x40, 0x09, 0x40, 0x00, 0xC3});  // mov dword [rsp],..; ret
    CompiledBlock* patched = publish(kCode64 + 0x700, {0xE8, 0xFB, 0x00, 0x00, 0x00});  // call +0x800
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = stack;
    EXPECT_EQ(test::execute_like_dispatcher(jit, *patched, cpu), JitExecResult::Continue);
    EXPECT_EQ(cpu.gpr.rsp, stack);
    EXPECT_EQ(cpu.rip, ((kCode64 + 0x705) & ~u64{0xFFFFFFFF}) | 0x400940u);
    EXPECT_EQ(jit.shadow_tab_entry_for_test(stack).first, kCode64 + 0x705);
}

// A backward CALL counts against the hop budget, because it can close a cycle.
// The budget comes before its link guard, so a current link patches the guard
// away exactly as it does for a forward CALL; a loop of such calls that is
// longer than the budget still leaves the chain and finishes.
TEST_F(JitLinear64Test, BackwardCallLinksPastItsGuardAndKeepsTheHopBudget) {
    CountersOff counters_off;
    ScopedEnvironmentFlag native_callret("VITREO_JIT_NATIVE_CALLRET", "1");
    ScopedEnvironmentFlag arena("VITREO_JIT_NATIVE_CALLRET_ARENA", "1");
    ScopedEnvironmentFlag shadow("VITREO_JIT_SHADOW_RET", "1");
    ScopedEnvironmentFlag rspidx("VITREO_JIT_SHADOW_RSPIDX", "1");
    struct LinkOn {
        LinkOn() { JitCompiler::enable_jit_link(); }
        ~LinkOn() { JitCompiler::disable_jit_link(); }
    } link_on;
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel) ||
        !JitCompiler::backward_link_enabled() || std::getenv("VITREO_JIT_CALL_HEAD_PATCH")) {
        GTEST_SKIP() << "needs patched backward CALL direct links";
    }
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    std::vector<BasicBlock*> blocks;
    auto publish = [&](GuestAddr address, std::vector<u8> code) {
        EXPECT_TRUE(m_memory->write_bytes(address, code.data(), code.size()));
        BasicBlock block = build64(code);
        block.start_addr = address;
        BasicBlock* cached = m_cache->insert(std::move(block));
        CompiledBlock* compiled = jit.compile(*cached);
        ASSERT_NE(compiled, nullptr);
        jit.publish_compiled_block(*cached, *compiled);
        blocks.push_back(cached);
    };
    publish(kCode64 + 0x200, {0x48, 0xFF, 0xC3, 0xC3});               // inc rbx; ret
    publish(kCode64 + 0x905, {0xFF, 0xC9, 0x75, 0xF7});               // dec ecx; jnz 0x900
    publish(kCode64 + 0x900, {0xE8, 0xFB, 0xF8, 0xFF, 0xFF});         // call 0x200
    const u64 stack = kData64 + 0x2000;
    constexpr u32 kCalls = 3 * JitCompiler::kMaxLinkedHops;
    CpuState cpu = cpu64(0);
    cpu.rip = kCode64 + 0x900;
    cpu.gpr.rsp = stack;
    cpu.gpr.rbx = 0;
    cpu.gpr.rcx = kCalls;
    u32 entries = 0;
    // Nothing is published at 0x909, so the finished loop leaves the chain there.
    for (; cpu.rip != kCode64 + 0x909 && entries < kCalls; ++entries) {
        BasicBlock* next = m_cache->lookup(cpu.rip);
        ASSERT_NE(next, nullptr) << std::hex << cpu.rip;
        CompiledBlock code = compiled_from_cache(*next);
        ASSERT_EQ(test::execute_like_dispatcher(jit, code, cpu), JitExecResult::Continue);
    }
    EXPECT_EQ(cpu.gpr.rsp, stack);
    EXPECT_EQ(cpu.gpr.rbx, kCalls);
    EXPECT_EQ(static_cast<u32>(cpu.gpr.rcx), 0u);
    EXPECT_GT(entries, 3u) << "the budget must end a chain of backward calls";
    EXPECT_LT(entries, 200u) << "the calls did not link";
    const CompiledBlock call = compiled_from_cache(*blocks.back());
    const u32* const words = reinterpret_cast<const u32*>(call.code);
    bool patched = false;
    for (usize i = 0; i + 4 < call.code_size / sizeof(u32); ++i) {
        patched |= words[i] == arm64::b_imm(16) && (words[i + 1] & 0xFFE0001Fu) == 0x52800003u &&
                   (words[i + 4] & 0xFC000000u) == 0x94000000u;
    }
    EXPECT_TRUE(patched) << "the linked CALL still runs its generation guard";
}
