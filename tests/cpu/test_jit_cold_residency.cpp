// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// Cold-path residency (jit_compiler_cold_residency.hpp): cold-entry counters,
// the one residency recompile per block identity they request, and the
// stack-entry proof a block keeps failing. The cold piece driven here is a
// linear64 access to a mixed host page, whose fast-path guard sends every
// execution to the access's slow stub; expected guest results are the
// access's architectural ones (Intel SDM Vol. 3A 4.6, #PF -> the guest's
// STATUS_ACCESS_VIOLATION with the faulting address).

#include "jit_linear_fixture.hpp"
#include "runtime/execution/block_decoder.hpp"

#include <cstdlib>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

constexpr u32 kBlrX30 = 0xD63F03C0u;
constexpr u32 kThreshold = JitCompiler::kColdEntryThreshold;

// Threshold 0: residency without tiering (its interaction with the tier
// counter is test_jit_ir_tier.cpp's).
struct ResidencyOn {
    explicit ResidencyOn(JitCompiler& jit) : m_jit(jit) {
        JitCompiler::set_cold_residency_for_test(1);
        JitCompiler::set_ir_tier_threshold_for_test(0);
        m_jit.reset_cold_residency_for_test();
    }
    ~ResidencyOn() {
        m_jit.reset_cold_residency_for_test();
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        JitCompiler::set_cold_residency_for_test(-1);
    }
    JitCompiler& m_jit;
};

// Data words of the block's bound counter sites.
std::vector<u32> counter_words(const CompiledBlock& cb) {
    std::vector<u32> out;
    for (const WordRange& r : block_word_ranges(cb)) {
        for (const u32* w = r.begin; w + 2 < r.end; ++w) {
            if (w[0] == JitCompiler::cold_counter_site_word() && w[1] == kBlrX30) {
                out.push_back(w[2]);
            }
        }
    }
    return out;
}

}  // namespace

class JitColdResidencyTest : public JitLinear64Test {
protected:
    // kData64's host page with one guest page denied: every read of the host
    // page takes its access's slow stub.
    void make_read_mixed_data_page() {
        ASSERT_TRUE(m_memory->write_u64(kData64 + 0x100, kRo));
        ASSERT_TRUE(m_memory->write_u64(kData64 + 0x2000, kRw));
        ASSERT_TRUE(m_memory->protect_region(kData64 + 0x1000, 0x1000,
                                             MemoryProtection::None));
        ASSERT_NE(m_memory->linear_check_page_map()[kData64 >>
                                                    kLinearHostPageShift] &
                      kLinearCheckMixedRead,
                  0u);
    }

    // kData64's host page with its first guest page read-only: every write
    // of the host page takes its access's slow stub.
    void make_write_mixed_data_page() {
        ASSERT_TRUE(m_memory->write_u64(kData64 + 0x100, kRo));
        ASSERT_TRUE(m_memory->write_u64(kData64 + 0x2000, kRw));
        ASSERT_TRUE(m_memory->protect_region(kData64, 0x1000,
                                             MemoryProtection::Read));
        ASSERT_NE(m_memory->linear_check_page_map()[kData64 >>
                                                    kLinearHostPageShift],
                  0u);
    }

    BasicBlock* publish(const std::vector<u8>& code, CompiledBlock& out) {
        EXPECT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
        BasicBlock* cached = m_cache->insert(build64(code));
        CompiledBlock* cb = m_jit->compile(*cached);
        EXPECT_NE(cb, nullptr);
        if (cb == nullptr) return nullptr;
        // The compile's own record: the cache entry keeps no cold layout.
        out = *cb;
        m_jit->publish_compiled_block(*cached, *cb);
        return cached;
    }

    // A fresh compile of the bytes at kCode64, as the dispatcher's next entry
    // after a withdrawal makes (the cache entry may have released its decode).
    CompiledBlock recompile(const std::vector<u8>& code) {
        BasicBlock fresh = build64(code);
        CompiledBlock* cb = m_jit->compile(fresh);
        EXPECT_NE(cb, nullptr);
        return cb ? *cb : CompiledBlock{};
    }

    JitExecResult run_load(CompiledBlock& cb, GuestAddr ea, u64 want) {
        CpuState cpu = cpu64(ea);
        const JitExecResult r = test::execute_like_dispatcher(*m_jit, cb, cpu);
        EXPECT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rax, want);
        EXPECT_EQ(cpu.rip, kCode64 + 3);
        return r;
    }

    static constexpr u64 kRo = 0x1111111111111111ull;
    static constexpr u64 kRw = 0x2222222222222222ull;
    ScopedCompileMemoIsolation m_memo;
};

/// The leased stack proof, in a process that has no stack window.
class JitColdResidencyLeaseTest : public WithoutStackWindow<JitColdResidencyTest> {};

TEST_F(JitColdResidencyTest, CounterRequestsOneRecompileThatPlacesTheStubHot) {
    ResidencyOn on(*m_jit);
    make_read_mixed_data_page();
    const std::vector<u8> code = {0x48, 0x8B, 0x03};  // mov rax, [rbx]
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    // The counters and the recompile are shared by both tiers; under the
    // default policy this block is the IR tier's.
    const char* ir_env = std::getenv("VITREO_JIT_IR");
    const bool ir = ir_env == nullptr || ir_env[0] == '\0' ||
                    JitCompiler::ir_enabled_for(true);
    EXPECT_EQ(m_jit->ir_emit_active(), ir);
    const std::vector<u32> sites = counter_words(first);
    if (sites.empty()) GTEST_SKIP() << "no counted cold piece (split cold off)";
    ASSERT_EQ(sites.size(), 1u) << "one access, one memory stub";

    // Each execution enters the stub once and counts once; nothing is
    // requested below the threshold.
    const auto s0 = JitCompiler::cold_residency_stats();
    for (u32 k = 1; k < kThreshold; ++k) {
        ASSERT_EQ(run_load(first, kData64 + 0x2000, kRw), JitExecResult::Continue);
    }
    EXPECT_EQ(JitCompiler::cold_counter_value_for_test(sites[0]), kThreshold - 1);
    m_jit->service_cold_residency();
    EXPECT_EQ(JitCompiler::cold_residency_stats().requests, s0.requests);
    EXPECT_NE(cached->compiled_code, nullptr);

    // The threshold entry requests; the dispatcher withdraws only this block.
    const u32 link_gen = JitCompiler::link_generation_for_test();
    ASSERT_EQ(run_load(first, kData64 + 0x2000, kRw), JitExecResult::Continue);
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(s1.requests - s0.requests, 1u);
    EXPECT_EQ(s1.profiles - s0.profiles, 1u);
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, 1u);
    EXPECT_EQ(cached->compiled_code, nullptr);
    EXPECT_EQ(JitCompiler::link_generation_for_test(), link_gen)
        << "a residency recompile must not invalidate every direct edge";

    // The recompile is the residency variant: no counters, the stub placed
    // with the hot part, and the same results on both halves of the page.
    CompiledBlock variant = recompile(code);
    ASSERT_NE(variant.code, nullptr);
    EXPECT_EQ(m_jit->ir_emit_active(), ir);
    const auto s2 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(s2.variant_compiles - s1.variant_compiles, 1u);
    EXPECT_EQ(s2.variant_split_moves - s1.variant_split_moves, 1u);
    EXPECT_TRUE(counter_words(variant).empty());
    EXPECT_LT(variant.cold_size, first.cold_size);
    EXPECT_EQ(run_load(variant, kData64 + 0x2000, kRw), JitExecResult::Continue);
    EXPECT_EQ(run_load(variant, kData64 + 0x100, kRo), JitExecResult::Continue);

    // One per epoch: the old translation (still valid for any thread running
    // it) reaching the threshold again changes nothing.
    for (u32 k = 0; k < kThreshold; ++k) {
        ASSERT_EQ(run_load(first, kData64 + 0x2000, kRw), JitExecResult::Continue);
    }
    m_jit->service_cold_residency();
    const auto s3 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(s3.profiles, s2.profiles);
    EXPECT_EQ(s3.withdrawals, s2.withdrawals);
    CompiledBlock again = recompile(code);
    EXPECT_TRUE(counter_words(again).empty()) << "the profile must persist";

    // New code bytes at the same address are a new epoch, counted afresh.
    const std::vector<u8> rewritten = {0x48, 0x8B, 0x0B};  // mov rcx, [rbx]
    ASSERT_TRUE(m_memory->write_bytes(kCode64, rewritten.data(), rewritten.size()));
    CompiledBlock next = recompile(rewritten);
    EXPECT_EQ(counter_words(next).size(), 1u);
}

// div rcx with RDX != 0 takes the 128-bit dividend's deferred cold arm
// (Intel SDM Vol. 2A, DIV: RDX:RAX / RCX -> RAX, remainder -> RDX).
class JitColdArmCounterTest : public JitColdResidencyTest {
protected:
    const std::vector<u8> kDiv = {0x48, 0xF7, 0xF1};
    void divide_wide(CompiledBlock& cb) {
        CpuState cpu = cpu64(kData64);
        cpu.gpr.rdx = 1;
        cpu.gpr.rax = 5;
        cpu.gpr.rcx = 16;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, cb, cpu), JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        ASSERT_EQ(cpu.gpr.rax, 0x1000000000000000ull);
        ASSERT_EQ(cpu.gpr.rdx, 5u);
        ASSERT_EQ(cpu.rip, kCode64 + kDiv.size());
    }
};

TEST_F(JitColdArmCounterTest, EveryEntryCountsAndTheThresholdRecompilesOnce) {
    ResidencyOn on(*m_jit);
    // A run allocated before this one: the counters must not be shared.
    CompiledBlock other{};
    ASSERT_NE(publish({0x48, 0xF7, 0xF3}, other), nullptr);  // div rbx
    m_cache = std::make_unique<BlockCache>();
    m_jit->set_block_cache(m_cache.get());
    CompiledBlock first{};
    BasicBlock* cached = publish(kDiv, first);
    ASSERT_NE(cached, nullptr);
    const std::vector<u32> sites = counter_words(first);
    ASSERT_FALSE(sites.empty());
    ASSERT_FALSE(counter_words(other).empty());
    const auto total = [&] {
        u32 n = 0;
        for (u32 w : sites) n = std::max(n, JitCompiler::cold_counter_value_for_test(w));
        return n;
    };
    for (u32 k = 1; k < kThreshold; ++k) divide_wide(first);
    EXPECT_EQ(total(), kThreshold - 1);
    for (u32 w : counter_words(other)) {
        EXPECT_EQ(JitCompiler::cold_counter_value_for_test(w), 0u);
    }
    const auto s0 = JitCompiler::cold_residency_stats();
    m_jit->service_cold_residency();
    EXPECT_NE(cached->compiled_code, nullptr);
    divide_wide(first);
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(s1.requests - s0.requests, 1u);
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, 1u);
    EXPECT_EQ(cached->compiled_code, nullptr);
    CompiledBlock variant = recompile(kDiv);
    ASSERT_NE(variant.code, nullptr);
    EXPECT_TRUE(counter_words(variant).empty());
    divide_wide(variant);
}

// With no counter run left, a new translation must not count at all: a shared
// stand-in counter would be written by every thread on every cold entry, for
// requests nobody can service.
TEST_F(JitColdArmCounterTest, FullCounterRegionLeavesNewBlocksUncounted) {
    ResidencyOn on(*m_jit);
    CompiledBlock counted{};
    ASSERT_NE(publish(kDiv, counted), nullptr);
    ASSERT_FALSE(counter_words(counted).empty());
    JitCompileMemo::clear_compile_memo();
    m_cache = std::make_unique<BlockCache>();
    m_jit->set_block_cache(m_cache.get());

    const auto s0 = JitCompiler::cold_residency_stats();
    CompiledBlock uncounted{};
    JitCompiler::set_cold_runs_full_for_test(true);
    BasicBlock* cached = publish(kDiv, uncounted);
    JitCompiler::set_cold_runs_full_for_test(false);
    ASSERT_NE(cached, nullptr);
    EXPECT_TRUE(counter_words(uncounted).empty());
    EXPECT_EQ(JitCompiler::cold_residency_stats().counter_runs, s0.counter_runs);
    for (u32 k = 0; k < kThreshold; ++k) divide_wide(uncounted);
    m_jit->service_cold_residency();
    EXPECT_EQ(JitCompiler::cold_residency_stats().requests, s0.requests);
    EXPECT_NE(cached->compiled_code, nullptr);
}

TEST_F(JitColdResidencyTest, RecompiledStoreStillFaultsPrecisely) {
    ResidencyOn on(*m_jit);
    make_write_mixed_data_page();
    const std::vector<u8> code = {0x48, 0x89, 0x03};  // mov [rbx], rax
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    if (counter_words(first).empty()) {
        GTEST_SKIP() << "no counted cold piece (split cold off)";
    }
    for (u32 k = 0; k < kThreshold; ++k) {
        CpuState cpu = cpu64(kData64 + 0x2000);
        cpu.gpr.rax = k;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, first, cpu),
                  JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
    }
    m_jit->service_cold_residency();
    ASSERT_EQ(cached->compiled_code, nullptr);
    CompiledBlock variant = recompile(code);
    ASSERT_NE(variant.code, nullptr);
    EXPECT_TRUE(counter_words(variant).empty());

    // The read-only page rejects the store at the instruction's RIP with the
    // exact address, leaving memory untouched.
    CpuState ro = cpu64(kData64 + 0x100);
    ro.gpr.rax = 0xDEADBEEFDEADBEEFull;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, variant, ro),
              JitExecResult::Continue);
    ASSERT_TRUE(ro.pending_raise.active);
    EXPECT_EQ(ro.pending_raise.code, 0xC0000005u);
    EXPECT_EQ(ro.pending_raise.args[0], 1u);
    EXPECT_EQ(ro.pending_raise.args[1], kData64 + 0x100);
    EXPECT_EQ(ro.rip, kCode64);
    EXPECT_EQ(m_memory->read_u64(kData64 + 0x100).value_or(0), kRo);

    // The read-write page of the same host page takes it.
    CpuState rw = cpu64(kData64 + 0x2000);
    rw.gpr.rax = 0xFEEDFACEFEEDFACEull;
    EXPECT_EQ(test::execute_like_dispatcher(*m_jit, variant, rw),
              JitExecResult::Continue);
    EXPECT_FALSE(rw.pending_raise.active);
    EXPECT_EQ(rw.rip, kCode64 + 3);
    EXPECT_EQ(m_memory->read_u64(kData64 + 0x2000).value_or(0),
              0xFEEDFACEFEEDFACEull);
}

// mov rax,[rsp+8]; add rax,rbx; mov rcx,[rsp+16]. The add does not change
// RSP or memory, so one entry check still covers both loads (Intel SDM Vol.
// 2A ADD r64,r64: flags and the destination only).
TEST_F(JitColdResidencyLeaseTest, StackProofCoversLoadsAroundRegisterArithmetic) {
    const std::vector<u8> code = {0x48, 0x8B, 0x44, 0x24, 0x08,
                                  0x48, 0x01, 0xD8,
                                  0x48, 0x8B, 0x4C, 0x24, 0x10};
    constexpr GuestAddr stack = kData64 + 0x1000;
    ASSERT_TRUE(m_memory->write_u64(stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(stack + 16, 20));
    CompiledBlock block{};
    ASSERT_NE(publish(code, block), nullptr);
    ASSERT_TRUE(block.requires_protection_lease);
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = stack;
    cpu.gpr.rbx = 1;
    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, block, cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.rax, 11u);
    EXPECT_EQ(cpu.gpr.rcx, 20u);

    // add rsp, imm8 moves the frame. The proof must not apply.
    const std::vector<u8> moves_rsp = {0x48, 0x8B, 0x44, 0x24, 0x08,
                                       0x48, 0x83, 0xC4, 0x08,
                                       0x48, 0x8B, 0x4C, 0x24, 0x10};
    CompiledBlock shifted{};
    ASSERT_NE(publish(moves_rsp, shifted), nullptr);
    EXPECT_FALSE(shifted.requires_protection_lease);
}

// add rax,1; jmp to `xor ecx,ecx`. The successor redefines every flag
// before any read or fault, so the add's flag record must not be required
// for the result (Intel SDM Vol. 2A ADD/XOR).
TEST_F(JitColdResidencyTest, SuccessorRewritingFlagsKeepsTheArithmetic) {
    ResidencyOn on(*m_jit);
    const u8 code[] = {
        0x48, 0x83, 0xC0, 0x01,
        0xE9, 0x07, 0x00, 0x00, 0x00,
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
        0x31, 0xC9,
    };
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code, sizeof(code)));
    CpuState cpu = cpu64(0);
    cpu.rip = kCode64;
    cpu.gpr.rax = 5;
    cpu.gpr.rcx = 99;
    for (int step = 0; step < 3 && cpu.rip < kCode64 + sizeof(code); ++step) {
        BasicBlock block = cli::decode_basic_block(*m_memory, cpu.rip, true);
        ASSERT_GT(block.instruction_count, 0u);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        m_jit->publish_compiled_block(block, *compiled);
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue);
    }
    EXPECT_EQ(cpu.gpr.rax, 6u);
    EXPECT_EQ(cpu.gpr.rcx, 0u);
}

// xor rax,rax; add rax,1; jmp to `jz; mov ebx,7`. ZF after the add is 0,
// so the branch falls through. Dropping the add's flags would be visible
// here if the old xor ZF (1) were what jz read.
TEST_F(JitColdResidencyTest, SuccessorThatReadsFlagsStillSeesThem) {
    ResidencyOn on(*m_jit);
    const u8 code[] = {
        0x48, 0x31, 0xC0,
        0x48, 0x83, 0xC0, 0x01,
        0xE9, 0x14, 0x00, 0x00, 0x00,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0x74, 0x05,
        0xBB, 0x07, 0x00, 0x00, 0x00,
    };
    ASSERT_EQ(12 + 20, 32);
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code, sizeof(code)));
    CpuState cpu = cpu64(0);
    cpu.rip = kCode64;
    cpu.gpr.rax = 99;
    cpu.gpr.rbx = 0;
    for (int step = 0; step < 4 && cpu.rip < kCode64 + sizeof(code); ++step) {
        BasicBlock block = cli::decode_basic_block(*m_memory, cpu.rip, true);
        ASSERT_GT(block.instruction_count, 0u);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        m_jit->publish_compiled_block(block, *compiled);
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue);
    }
    EXPECT_EQ(cpu.gpr.rax, 1u);
    EXPECT_EQ(cpu.gpr.rbx, 7u);
}

// mov rax,[rsp+8]; mov rbx,[rcx]; mov rdx,[rsp+16]. The middle load is not
// the stack, so this is not the pure entry proof. Both stack loads still
// return the bytes at those addresses (Intel SDM Vol. 2A MOV).
TEST_F(JitColdResidencyTest, StackLoadsBesideOtherMemoryKeepTheirValues) {
    const std::vector<u8> code = {0x48, 0x8B, 0x44, 0x24, 0x08,
                                  0x48, 0x8B, 0x19,
                                  0x48, 0x8B, 0x54, 0x24, 0x10};
    constexpr GuestAddr stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->write_u64(stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(stack + 16, 20));
    ASSERT_TRUE(m_memory->write_u64(kData64 + 0x180, 7));
    CompiledBlock block{};
    ASSERT_NE(publish(code, block), nullptr);
    EXPECT_FALSE(block.requires_protection_lease);
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = stack;
    cpu.gpr.rcx = kData64 + 0x180;
    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, block, cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.rax, 10u);
    EXPECT_EQ(cpu.gpr.rbx, 7u);
    EXPECT_EQ(cpu.gpr.rdx, 20u);
}

// The same three loads, then a jump. The lease drop on that edge must not
// replace the guest target, or control never reaches the mov.
TEST_F(JitColdResidencyTest, StackLoadsJumpToTheNextBlock) {
    const u8 code[] = {
        0x48, 0x8B, 0x44, 0x24, 0x08,
        0x48, 0x8B, 0x19,
        0x48, 0x8B, 0x54, 0x24, 0x10,
        0xE9, 0x00, 0x00, 0x00, 0x00,
        0x49, 0xC7, 0xC0, 0x07, 0x00, 0x00, 0x00,
        0xEB, 0xFE,
    };
    constexpr u32 kMovEnd = 24;
    constexpr GuestAddr stack = kData64 + 0x3200;
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code, sizeof(code)));
    ASSERT_TRUE(m_memory->write_u64(stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(stack + 16, 20));
    ASSERT_TRUE(m_memory->write_u64(kData64 + 0x1A0, 7));
    CpuState cpu = cpu64(0);
    cpu.rip = kCode64;
    cpu.gpr.rsp = stack;
    cpu.gpr.rcx = kData64 + 0x1A0;
    cpu.gpr.r8 = 0;
    for (int step = 0; step < 4 && cpu.rip < kCode64 + kMovEnd; ++step) {
        BasicBlock block = cli::decode_basic_block(*m_memory, cpu.rip, true);
        ASSERT_GT(block.instruction_count, 0u);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        m_jit->publish_compiled_block(block, *compiled);
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue)
            << std::hex << "rip=" << cpu.rip
            << " code=" << cpu.pending_raise.code
            << " a0=" << cpu.pending_raise.args[0]
            << " a1=" << cpu.pending_raise.args[1];
    }
    EXPECT_EQ(cpu.gpr.r8, 7u);
    EXPECT_GE(cpu.rip, kCode64 + kMovEnd);
    EXPECT_FALSE(cpu.pending_raise.active)
        << std::hex << "rip=" << cpu.rip
        << " code=" << cpu.pending_raise.code
        << " a0=" << cpu.pending_raise.args[0]
        << " a1=" << cpu.pending_raise.args[1]
        << " rax=" << cpu.gpr.rax << " rbx=" << cpu.gpr.rbx
        << " rdx=" << cpu.gpr.rdx << " r8=" << cpu.gpr.r8;
}

// Two [rsp+disp] loads make the span proof take its lease, then CALL/RET
// must come back to the next instruction. A host call inside that lease
// used to clobber the return target, so RET fetched address 0.
TEST_F(JitColdResidencyTest, StackLoadsCallAndReturn) {
    const u8 code[] = {
        0x48, 0x8B, 0x44, 0x24, 0x08,              // mov rax, [rsp+8]
        0x48, 0x8B, 0x4C, 0x24, 0x10,              // mov rcx, [rsp+0x10]
        0xE8, 0x09, 0x00, 0x00, 0x00,              // call ret_insn
        0x49, 0xC7, 0xC0, 0x07, 0x00, 0x00, 0x00,  // mov r8, 7
        0xEB, 0xFE,                                // jmp $
        0xC3,                                      // ret
    };
    constexpr u32 kAfterCall = 22;
    constexpr GuestAddr stack = kData64 + 0x3300;
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code, sizeof(code)));
    ASSERT_TRUE(m_memory->write_u64(stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(stack + 16, 20));
    CpuState cpu = cpu64(0);
    cpu.rip = kCode64;
    cpu.gpr.rsp = stack;
    cpu.gpr.r8 = 0;
    for (int step = 0; step < 6 && cpu.gpr.r8 != 7; ++step) {
        BasicBlock block = cli::decode_basic_block(*m_memory, cpu.rip, true);
        ASSERT_GT(block.instruction_count, 0u);
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        m_jit->publish_compiled_block(block, *compiled);
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, *compiled, cpu),
                  JitExecResult::Continue)
            << std::hex << "rip=" << cpu.rip
            << " code=" << cpu.pending_raise.code
            << " a1=" << cpu.pending_raise.args[1];
    }
    EXPECT_EQ(cpu.gpr.rax, 10u);
    EXPECT_EQ(cpu.gpr.rcx, 20u);
    EXPECT_EQ(cpu.gpr.r8, 7u);
    EXPECT_GE(cpu.rip, kCode64 + kAfterCall);
    EXPECT_FALSE(cpu.pending_raise.active)
        << std::hex << "rip=" << cpu.rip
        << " code=" << cpu.pending_raise.code
        << " a1=" << cpu.pending_raise.args[1];
}

// add rsp, 8 changes later stack addresses. [rsp] after the add is the old
// [rsp+8], not the qword that was at the entry RSP.
TEST_F(JitColdResidencyTest, StackProofStopsWhenRspChanges) {
    const std::vector<u8> code = {0x48, 0x8B, 0x44, 0x24, 0x08,
                                  0x48, 0x83, 0xC4, 0x08,
                                  0x48, 0x8B, 0x0C, 0x24};
    constexpr GuestAddr stack = kData64 + 0x2100;
    ASSERT_TRUE(m_memory->write_u64(stack, 99));
    ASSERT_TRUE(m_memory->write_u64(stack + 8, 10));
    CompiledBlock block{};
    ASSERT_NE(publish(code, block), nullptr);
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = stack;
    ASSERT_EQ(test::execute_like_dispatcher(*m_jit, block, cpu),
              JitExecResult::Continue);
    EXPECT_FALSE(cpu.pending_raise.active);
    EXPECT_EQ(cpu.gpr.rax, 10u);
    EXPECT_EQ(cpu.gpr.rcx, 10u);
    EXPECT_EQ(cpu.gpr.rsp, stack + 8);
}

// Intel SDM Vol. 2B MOV: a memory load into RSP/ESP changes the base of
// subsequent stack accesses. A proof for the old stack cannot authorize a
// read from a denied guest page in an otherwise mapped host page.
TEST_F(JitColdResidencyTest, StackPointerLoadCannotAuthorizeTheNewStack) {
    constexpr GuestAddr new_stack = 0x05000000;
    constexpr GuestAddr old_stack = kData64 + 0x3000;
    ASSERT_TRUE(m_memory->map_region(new_stack, 0x4000,
                                    MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(new_stack + 8, 42));
    ASSERT_TRUE(m_memory->protect_region(new_stack, 0x1000,
                                        MemoryProtection::None));
    ASSERT_TRUE(m_memory->write_u64(old_stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(old_stack + 16, 20));
    ASSERT_TRUE(m_memory->write_u64(old_stack + 24, new_stack));
    for (bool wide : {true, false}) {
        SCOPED_TRACE(wide ? "RSP" : "ESP");
        std::vector<u8> code = {
            0x48, 0x8B, 0x44, 0x24, 0x08, // mov rax,[rsp+8]
            0x48, 0x8B, 0x54, 0x24, 0x10, // mov rdx,[rsp+16]
        };
        if (wide) code.push_back(0x48);
        code.insert(code.end(), {0x8B, 0x64, 0x24, 0x18}); // mov rsp/esp,[rsp+24]
        const u32 fault_offset = code.size();
        code.insert(code.end(), {0x48, 0x8B, 0x4C, 0x24, 0x08}); // mov rcx,[rsp+8]
        CompiledBlock block{};
        ASSERT_NE(publish(code, block), nullptr);
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = old_stack;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, block, cpu),
                  JitExecResult::Continue);
        EXPECT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.pending_raise.args[0], 0u);
        EXPECT_EQ(cpu.pending_raise.args[1], new_stack + 8);
        EXPECT_EQ(cpu.rip, kCode64 + fault_offset);
        EXPECT_EQ(cpu.gpr.rsp, new_stack);
        EXPECT_EQ(cpu.gpr.rax, 10u);
        EXPECT_EQ(cpu.gpr.rdx, 20u);
    }
}

TEST_F(JitColdResidencyLeaseTest, ContendedSpanEntryPublishesItsOwnRip) {
    const std::vector<u8> code = {
        0x48, 0x8B, 0x44, 0x24, 0x08, // mov rax,[rsp+8]
        0x48, 0x8B, 0x19,             // mov rbx,[rcx]
        0x48, 0x8B, 0x54, 0x24, 0x10, // mov rdx,[rsp+16]
    };
    CompiledBlock block{};
    ASSERT_NE(publish(code, block), nullptr);
    ASSERT_FALSE(block.requires_protection_lease);
    CpuState cpu = cpu64(kData64);
    cpu.gpr.rsp = kData64 + 0x3000;
    // A direct linked hop leaves CpuState.rip at an earlier block. No
    // instruction of this block may retire when its entry proof deopts.
    cpu.rip = kCode64 - 16;
    cpu.jit_iters = 7;
    cpu.flag_op = CpuState::FlagOp::Sub32;  // CMP of equal values
    cpu.flag_src = 9;
    cpu.flag_dst = 0;
    // Use the same published layout the inline lease reads, without a
    // racing writer or a test-only production entry point.
    auto* writer = reinterpret_cast<std::atomic<u32>*>(
        reinterpret_cast<u8*>(m_memory.get()) +
        GuestMemory::linear_proof_writer_offset());
    writer->store(1, std::memory_order_seq_cst);
    const auto result = test::execute_like_dispatcher(*m_jit, block, cpu);
    writer->store(0, std::memory_order_seq_cst);
    EXPECT_EQ(result, JitExecResult::Unsupported);
    EXPECT_EQ(cpu.rip, kCode64);
    EXPECT_EQ(cpu.jit_iters, 0u);
    EXPECT_EQ(cpu.flag_op, CpuState::FlagOp::Sub32);
    EXPECT_EQ(cpu.flag_src, 9u);
    EXPECT_EQ(cpu.flag_dst, 0u);
    EXPECT_FALSE(cpu.pending_raise.active);
}

TEST_F(JitColdResidencyTest, PartialStackPointerWritesEndTheSpan) {
    constexpr GuestAddr old_stack = kData64 + 0x3F00;
    constexpr GuestAddr new_stack = kData64 + 0x3FF0;
    ASSERT_TRUE(m_memory->map_region(kData64 + 0x4000, 0x4000,
                                    MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->write_u64(old_stack + 8, 10));
    ASSERT_TRUE(m_memory->write_u64(old_stack + 16, 20));
    ASSERT_TRUE(m_memory->protect_region(kData64 + 0x4000, 0x1000,
                                        MemoryProtection::None));
    for (bool word : {true, false}) {
        SCOPED_TRACE(word ? "SP" : "SPL");
        std::vector<u8> code = {
            0x48, 0x8B, 0x44, 0x24, 0x08,
            0x48, 0x8B, 0x54, 0x24, 0x10,
        };
        if (word) code.insert(code.end(), {0x66, 0xBC, 0xF0, 0x3F});
        else code.insert(code.end(), {0x40, 0xB4, 0xF0});
        const u32 fault_offset = code.size();
        code.insert(code.end(), {0x48, 0x8B, 0x4C, 0x24, 0x20});
        CompiledBlock block{};
        ASSERT_NE(publish(code, block), nullptr);
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = old_stack;
        EXPECT_EQ(test::execute_like_dispatcher(*m_jit, block, cpu),
                  JitExecResult::Continue);
        EXPECT_TRUE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.pending_raise.code, 0xC0000005u);
        EXPECT_EQ(cpu.pending_raise.args[1], new_stack + 0x20);
        EXPECT_EQ(cpu.rip, kCode64 + fault_offset);
        EXPECT_EQ(cpu.gpr.rsp, new_stack);
    }
}

TEST_F(JitColdResidencyTest, StackChangingLoopRechecksTheSpan) {
    ASSERT_TRUE(m_memory->map_region(kData64 + 0x4000, 0x4000,
                                    MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->protect_region(kData64 + 0x4000, 0x1000,
                                        MemoryProtection::None));
    const std::vector<u8> code = {
        0x48, 0x8B, 0x44, 0x24, 0x08, // mov rax,[rsp+8]
        0x48, 0x8B, 0x54, 0x24, 0x10, // mov rdx,[rsp+16]
        0x48, 0x83, 0xC4, 0x10,       // add rsp,16
        0xFF, 0xC9,                   // dec ecx
        0x75, 0xEE,                   // jnz start
    };
    CompiledBlock block{};
    ASSERT_NE(publish(code, block), nullptr);
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = kData64 + 0x3FD0;
    cpu.gpr.rcx = 3;
    auto result = JitExecResult::Continue;
    for (unsigned entry = 0; entry < 3 && cpu.gpr.rcx != 0 &&
         !cpu.pending_raise.active && result == JitExecResult::Continue; ++entry) {
        result = test::execute_like_dispatcher(*m_jit, block, cpu);
    }
    // The third iteration's second load is on the denied page. Either the
    // entry proof rejects it or the access itself faults; it cannot finish.
    EXPECT_TRUE(cpu.pending_raise.active || result == JitExecResult::Unsupported);
    EXPECT_NE(cpu.gpr.rcx, 0u);
    EXPECT_EQ(cpu.gpr.rsp, kData64 + 0x3FF0);
}

TEST_F(JitColdResidencyLeaseTest, RepeatedStackProofDeoptsDropTheProofOnce) {
    ResidencyOn on(*m_jit);
    // mov rax, [rsp+8] ; mov rcx, [rsp+16]
    const std::vector<u8> code = {0x48, 0x8B, 0x44, 0x24, 0x08,
                                  0x48, 0x8B, 0x4C, 0x24, 0x10};
    constexpr GuestAddr stack = kData64 + 0x1000;
    constexpr u64 a = 0x1122334455667788ull;
    constexpr u64 b = 0x8877665544332211ull;
    ASSERT_TRUE(m_memory->write_u64(stack + 8, a));
    ASSERT_TRUE(m_memory->write_u64(stack + 16, b));
    CompiledBlock first{};
    BasicBlock* cached = publish(code, first);
    ASSERT_NE(cached, nullptr);
    if (!first.requires_protection_lease) {
        GTEST_SKIP() << "the stack-entry proof is not in effect";
    }
    // The stack's host page becomes mixed after the compile: the entry proof
    // rejects every entry and the interpreter runs the block.
    ASSERT_TRUE(m_memory->protect_region(kData64 + 0x3000, 0x1000,
                                         MemoryProtection::None));
    const auto s0 = JitCompiler::cold_residency_stats();
    for (u32 k = 0; k < JitCompiler::kStackProofDeoptThreshold; ++k) {
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = stack;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, first, cpu),
                  JitExecResult::Unsupported);
        ASSERT_EQ(cpu.rip, kCode64);
    }
    m_jit->service_cold_residency();
    const auto s1 = JitCompiler::cold_residency_stats();
    EXPECT_EQ(s1.proof_drops - s0.proof_drops, 1u);
    EXPECT_EQ(s1.withdrawals - s0.withdrawals, 1u);
    EXPECT_EQ(cached->compiled_code, nullptr);

    CompiledBlock variant = recompile(code);
    ASSERT_NE(variant.code, nullptr);
    EXPECT_FALSE(variant.requires_protection_lease);
    for (u32 k = 0; k < 2 * JitCompiler::kStackProofDeoptThreshold; ++k) {
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = stack;
        ASSERT_EQ(test::execute_like_dispatcher(*m_jit, variant, cpu),
                  JitExecResult::Continue);
        ASSERT_FALSE(cpu.pending_raise.active);
        ASSERT_EQ(cpu.gpr.rax, a);
        ASSERT_EQ(cpu.gpr.rcx, b);
        ASSERT_EQ(cpu.rip, kCode64 + code.size());
    }
    m_jit->service_cold_residency();
    EXPECT_EQ(JitCompiler::cold_residency_stats().withdrawals, s1.withdrawals);
}

// Tier policy by code origin: a block outside any clean loaded image (code
// the guest generated at run time) compiles tier 0 first and pays the IR
// after kDynamicCodeIrTierThreshold entries; a block of a clean image keeps
// IR on its first compile; an explicit threshold applies to both.
TEST_F(JitLinear64Test, RunTimeGeneratedCodeTiersUpAfterEntriesImageCodeDoesNot) {
    if (std::getenv("VITREO_JIT_IR_TIER_THRESHOLD") != nullptr) {
        GTEST_SKIP() << "an explicit threshold overrides the default policy";
    }
    const std::vector<u8> code = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};  // mov eax,42; ret
    ASSERT_TRUE(m_memory->write_bytes(kCode64, code.data(), code.size()));
    BasicBlock block = build64(code);

    EXPECT_EQ(m_jit->ir_tier_threshold_for(block),
              JitCompiler::kDynamicCodeIrTierThreshold);

    JitCompiler::set_ir_tier_threshold_for_test(1);
    EXPECT_EQ(m_jit->ir_tier_threshold_for(block), 1u);
    JitCompiler::set_ir_tier_threshold_for_test(-1);

    m_memory->images().register_image(
        GuestImageIdentity{kCode64, kCode64 + 0x4000, 0x51ull, kCode64});
    EXPECT_EQ(m_jit->ir_tier_threshold_for(block), JitCompiler::ir_tier_threshold());

    // A patched page of the image is run-time code again.
    m_memory->images().note_modified(kCode64, 1);
    EXPECT_EQ(m_jit->ir_tier_threshold_for(block),
              JitCompiler::kDynamicCodeIrTierThreshold);
}

namespace {
// AMD APM vol. 1, Conditional Jumps. The distant target is an exit.
// Only the fall-through executes the ADD, which overwrites the CMP flags.
void check_distant_guards(GuestMemory& memory, JitCompiler& jit, GuestAddr base, bool wide) {
    if (std::getenv("VITREO_JIT_TRACE_SPAN") || std::getenv("VITREO_JIT_MAX_TRACE_JCCS") ||
        std::getenv("VITREO_JIT_IR_TIER_THRESHOLD") ||
        std::getenv(wide ? "VITREO_JIT_TRACES64" : "VITREO_JIT_TRACES")) {
        GTEST_SKIP() << "requires the default trace and tier policy";
    }
    for (bool backward : {false, true}) {
        const GuestAddr pc = base + (backward ? 0x800 : 0x400);
        // cmp eax,0 / jne +/-512 / add ecx,1 / jmp +512 (a short forward JMP
        // would not end the block)
        u8 code[] = {0x83, 0xf8, 0, 0x0f, 0x85, 0, 2, 0, 0,
                     0x83, 0xc1, 1, 0xe9, 0, 2, 0, 0};
        if (backward) {
            code[6] = 0xfe;
            code[7] = code[8] = 0xff;
        }
        ASSERT_TRUE(memory.write_bytes(pc, code, sizeof(code)));
        auto block = cli::decode_basic_block(memory, pc, wide);
        ASSERT_EQ(block.instruction_count, 4u);
        ASSERT_TRUE(block.traced_distant_guard);
        EXPECT_TRUE(cli::decode_basic_block(memory, pc, wide).traced_distant_guard);
        EXPECT_EQ(jit.ir_tier_threshold_for(block), JitCompiler::kDefaultIrTierThreshold);
        JitCompiler::set_ir_tier_threshold_for_test(19);
        EXPECT_EQ(jit.ir_tier_threshold_for(block), 19u);
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        auto* compiled = jit.compile(block);
        ASSERT_NE(compiled, nullptr);
        jit.publish_compiled_block(block, *compiled);
        for (bool taken : {false, true}) {
            CpuState cpu;
            if (wide) cpu.init_long_mode();
            else cpu.init_protected_mode();
            cpu.rip = pc;
            cpu.gpr.set32(EAX, taken ? 1u : 0u);
            cpu.gpr.rcx = 0x7fffffffu;
            CpuState ref = cpu;
            Interpreter interp(ref, memory);
            (void)interp.run(taken ? 2 : 4);
            ASSERT_EQ(test::execute_like_dispatcher(jit, *compiled, cpu), JitExecResult::Continue);
            ref.materialize_lazy_flags();
            cpu.materialize_lazy_flags();
            EXPECT_EQ(cpu.rip, ref.rip);
            EXPECT_EQ(cpu.gpr.rcx, ref.gpr.rcx);
            EXPECT_EQ(cpu.flags.rflags, ref.flags.rflags);
        }
    }
    // A local backedge and a guard ending exactly at a page boundary
    // both end the block. Neither should select early IR compilation.
    const u8 loop[] = {0x0f, 0x85, 0xfa, 0xff, 0xff, 0xff};
    const u8 guard[] = {0x0f, 0x85, 0, 2, 0, 0};
    const auto edge = base + 0x1000 - sizeof(guard);
    ASSERT_TRUE(memory.write_bytes(base, loop, sizeof(loop)));
    ASSERT_TRUE(memory.write_bytes(edge, guard, sizeof(guard)));
    for (const auto pc : {base, edge}) {
        const auto end = cli::decode_basic_block(memory, pc, wide);
        EXPECT_EQ(end.instruction_count, 1u);
        EXPECT_FALSE(end.traced_distant_guard);
        EXPECT_EQ(jit.ir_tier_threshold_for(end), JitCompiler::kDynamicCodeIrTierThreshold);
    }
    // Same bytes and RIP, different memo policy. In a clean image only a
    // 64-bit trace goes past a distant exit, and only past a forward one.
    memory.images().register_image(GuestImageIdentity{base, base + 0x4000, 0x52ull, base});
    EXPECT_EQ(cli::decode_basic_block(memory, base + 0x400, wide).instruction_count,
              wide ? 4u : 2u);
    EXPECT_EQ(cli::decode_basic_block(memory, base + 0x800, wide).instruction_count, 2u);
    memory.images().note_modified(base + 0x400, 1);
    EXPECT_EQ(cli::decode_basic_block(memory, base + 0x400, wide).instruction_count, 4u);
}
} // namespace

TEST_F(JitLinearTest, DistantGuardPreservesBothExits) {
    check_distant_guards(*m_memory, *m_jit, kCode, false);
}

TEST_F(JitLinear64Test, DistantGuardPreservesBothExits) {
    check_distant_guards(*m_memory, *m_jit, kCode64, true);
}
