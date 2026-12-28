// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// VITREO_JIT_CALL_CONT_INLINE: a native CALL's return continuation compiled
// right after its BL (the callee's native RET lands in it directly), its
// fail-closed paths (guest write to its bytes, link-generation bump) and the
// native-return edge cases around it.

#include <optional>
#include <string>
#include "jit_linear_fixture.hpp"
#include "ir_tier1_first_compile.hpp"

namespace vitreo::cpu::jit::test {
namespace {

struct ContChain {
    ScopedEnvironmentFlag native{"VITREO_JIT_NATIVE_CALLRET", "1"};
    // Inline continuations are arena-only; the chain is images-only by default.
    ScopedEnvironmentFlag arena{"VITREO_JIT_NATIVE_CALLRET_ARENA", "1"};
    ScopedEnvironmentFlag shadow{"VITREO_JIT_SHADOW_RET", "1"};
    ScopedEnvironmentFlag rspidx{"VITREO_JIT_SHADOW_RSPIDX", "1"};
    ScopedEnvironmentFlag cont{"VITREO_JIT_CALL_CONT_INLINE", "1"};
    // Native calls only, unless a test asks for the function in the trace.
    ScopedEnvironmentFlag callee;
    explicit ContChain(bool inline_callees = false)
        : callee{"VITREO_JIT_CALLEE_INLINE", inline_callees ? "1" : "0"} {
        JitCompiler::set_inline_cont_in_cold_code_for_test(true);
    }
    ~ContChain() { JitCompiler::set_inline_cont_in_cold_code_for_test(false); }
};
struct LinkOn {
    LinkOn() { JitCompiler::enable_jit_link(); }
    ~LinkOn() { JitCompiler::disable_jit_link(); }
};

// rel32 for a 5-byte CALL/JMP at @p at to @p to.
std::vector<u8> rel5(u8 op, GuestAddr at, GuestAddr to) {
    const i32 d = static_cast<i32>(static_cast<i64>(to) - static_cast<i64>(at + 5));
    return {op, static_cast<u8>(d), static_cast<u8>(d >> 8),
            static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
}
std::vector<u8> cat(std::initializer_list<std::vector<u8>> parts) {
    std::vector<u8> out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

class JitCallContInlineTest : public JitLinear64Test {
protected:
    void SetUp() override {
        JitLinear64Test::SetUp();
        // Undecoded memory past a test's bytes must end a segment at once
        // (INT3), not run on as ADD [RAX],AL.
        std::vector<u8> fill(0x4000, 0xCC);
        ASSERT_TRUE(m_memory->write_bytes(kCode64, fill.data(), fill.size()));
    }
    // Write @p code at @p at; with @p compile, decode exactly those bytes as
    // one block, compile and publish it.
    CompiledBlock* place(JitCompiler& jit, GuestAddr at, const std::vector<u8>& code,
                         bool compile = true) {
        EXPECT_TRUE(m_memory->write_bytes(at, code.data(), code.size()));
        if (!compile) return nullptr;
        BasicBlock block = build64(code);
        block.start_addr = at;
        BasicBlock* cached = m_cache->insert(std::move(block));
        EXPECT_NE(cached, nullptr);
        CompiledBlock* compiled = jit.compile(*cached);
        EXPECT_NE(compiled, nullptr);
        if (compiled != nullptr) jit.publish_compiled_block(*cached, *compiled);
        return compiled;
    }
    bool native_call_links() {
        return JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel);
    }
    /// Writes are reported to translated code only where code may run.
    void report_writes() {
        ASSERT_TRUE(m_memory->protect_region(kCode64, 0x4000,
                                             MemoryProtection::ReadWriteExecute));
    }
    static constexpr u64 kStack = kData64 + 0x2000;
};

// outer: call f ; mov rdx,rax ; add rdx,1 ; jmp X     f: mov eax,7 ; ret
// The bytes after the CALL are not compiled as a block of their own, so the
// only way to reach X with rdx = 8 is the inline continuation.
TEST_F(JitCallContInlineTest, NativeReturnLandsInInlineContinuation) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300;
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    place(jit, kCode64 + 5,
          cat({{0x48, 0x89, 0xC2, 0x48, 0x83, 0xC2, 0x01}, rel5(0xE9, kCode64 + 12, x)}),
          /*compile=*/false);
    const u64 before = JitCompiler::inline_cont_registered_for_test();
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, f));
    ASSERT_NE(outer, nullptr);
    EXPECT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 1)
        << "the continuation was not compiled inline";
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rdx = 0x1234;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.rax, 7u);
        EXPECT_EQ(cpu.gpr.rdx, 8u);
        EXPECT_EQ(cpu.gpr.rsp, kStack);
        EXPECT_EQ(cpu.rip, x);
        EXPECT_EQ(jit.shadow_tab_live_entries_for_test(), 0u);
    }
}

// CALL r/m (VITREO_JIT_SHADOW_CALL_IND): the inline-cache hop BLRs into the
// callee and its native RET lands in the continuation after that BLR; the
// cache's miss paths are emitted out of line. Also a CALL r/m segment.
//   outer: call rax ; (seg 1) mov rdx,rax ; call rbx ; (seg 2) add rdx,rax ; jmp X
TEST_F(JitCallContInlineTest, IndirectCallReturnsIntoInlineContinuation) {
    // Stencil CALL r/m tails: tier-1 IR ones probe the inline cache (and so
    // BLR) only with VITREO_JIT_IR_IND_IC, which is latched at first use.
    vitreo::cpu::jit::test::IrTier0FirstCompile stencil_tails;
    ContChain chain;
    ScopedEnvironmentFlag call_ind{"VITREO_JIT_SHADOW_CALL_IND", "1"};
    ScopedEnvironmentFlag cont_ind{"VITREO_JIT_CALL_CONT_INLINE_IND", "1"};
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, g = kCode64 + 0x240, x = kCode64 + 0x300;
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});  // mov eax,7 ; ret
    place(jit, g, {0x83, 0xC0, 0x05, 0xC3});              // add eax,5 ; ret
    place(jit, kCode64 + 2, {0x48, 0x89, 0xC2, 0xFF, 0xD3}, false);  // mov rdx,rax ; call rbx
    place(jit, kCode64 + 7, cat({{0x48, 0x01, 0xC2}, rel5(0xE9, kCode64 + 10, x)}), false);
    const u64 before = JitCompiler::inline_cont_registered_for_test();
    CompiledBlock* outer = place(jit, kCode64, {0xFF, 0xD0});        // call rax
    ASSERT_NE(outer, nullptr);
    EXPECT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 2)
        << "CALL r/m continuations were not compiled inline";
    for (int round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rax = f;
        cpu.gpr.set64(EBX, g);
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        if (cpu.rip != x) continue;  // a cold inline-cache miss may exit first
        EXPECT_EQ(cpu.gpr.rax, 12u);
        EXPECT_EQ(cpu.gpr.rdx, 19u);  // 7 + 12
        EXPECT_EQ(cpu.gpr.rsp, kStack);
    }
    jit.invalidate_return_predictors_for_test();
    CpuState cpu = cpu64(0);
    cpu.gpr.rsp = kStack;
    cpu.gpr.rax = f;
    cpu.gpr.set64(EBX, g);
    EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
    EXPECT_EQ(cpu.rip, x) << "warm inline caches must reach X in one chain";
    EXPECT_EQ(cpu.gpr.rdx, 19u);
}

// Three CALLs in a row: the block holds two more segments, each one the
// continuation of the previous segment's CALL.
TEST_F(JitCallContInlineTest, ChainedSegmentsEachReturnInline) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300;
    // f: add eax,3 ; ret
    place(jit, f, {0x83, 0xC0, 0x03, 0xC3});
    // +5: inc rdx ; call f   (+0x0d: inc rdx ; call f)  (+0x15: add rdx,rax ; jmp x)
    place(jit, kCode64 + 0x05, cat({{0x48, 0xFF, 0xC2}, rel5(0xE8, kCode64 + 0x08, f)}), false);
    place(jit, kCode64 + 0x0D, cat({{0x48, 0xFF, 0xC2}, rel5(0xE8, kCode64 + 0x10, f)}), false);
    place(jit, kCode64 + 0x15, cat({{0x48, 0x01, 0xC2}, rel5(0xE9, kCode64 + 0x18, x)}), false);
    const u64 before = JitCompiler::inline_cont_registered_for_test();
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, f));
    ASSERT_NE(outer, nullptr);
    EXPECT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 3);
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rax = 1;
        cpu.gpr.rdx = 100;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.rax, 10u);
        EXPECT_EQ(cpu.gpr.rdx, 112u);  // 100 + 1 + 1 + rax
        EXPECT_EQ(cpu.gpr.rsp, kStack);
        EXPECT_EQ(cpu.rip, x);
        EXPECT_EQ(jit.shadow_tab_live_entries_for_test(), 0u);
    }
}

// if (ecx) rax = f(); rdx = rax + 1: the Jcc over the CALL lands where the
// callee's RET does, in the continuation, without leaving the block; and once a
// write made the continuation stale, both arrive at the new code.
TEST_F(JitCallContInlineTest, BranchOverTheCallJoinsItsContinuation) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    report_writes();
    for (const bool tier1 : {false, true}) {
        SCOPED_TRACE(tier1 ? "tier 1" : "stencils");
        std::optional<IrTier1FirstCompile> ir;
        std::optional<IrTier0FirstCompile> stencils;
        if (tier1) ir.emplace();
        else stencils.emplace();
        const GuestAddr base = kCode64 + (tier1 ? 0x1000 : 0);
        const GuestAddr f = base + 0x200, x = base + 0x300, cont = base + 9;
        JitCompiler jit(*m_memory);
        jit.set_block_cache(m_cache.get());
        place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});  // mov eax,7 ; ret
        const auto tail = [&](u8 imm) {  // lea rdx,[rax+imm] ; jmp x
            return cat({{0x48, 0x8D, 0x50, imm}, rel5(0xE9, cont + 4, x)});
        };
        place(jit, cont, tail(1), /*compile=*/false);
        const usize live = JitCompiler::inline_cont_live_for_test();
        const u64 before = JitCompiler::inline_cont_registered_for_test();
        // test ecx,ecx ; je +5 ; call f
        CompiledBlock* const outer = place(
            jit, base, cat({{0x85, 0xC9, 0x74, 0x05}, rel5(0xE8, base + 4, f)}));
        ASSERT_NE(outer, nullptr);
        ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 1);
        const auto run = [&](u64 rcx) {
            jit.invalidate_return_predictors_for_test();
            CpuState cpu = cpu64(0);
            cpu.gpr.rsp = kStack;
            cpu.gpr.rax = 40;
            cpu.gpr.rcx = rcx;
            EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
            EXPECT_EQ(cpu.gpr.rsp, kStack);
            return cpu;
        };
        for (const u64 rcx : {u64{0}, u64{1}, u64{0}}) {
            const CpuState cpu = run(rcx);
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rdx, rcx != 0 ? 8u : 41u);
        }
        const std::vector<u8> changed = tail(5);
        ASSERT_TRUE(m_memory->write_bytes(cont, changed.data(), changed.size()));
        EXPECT_EQ(JitCompiler::inline_cont_live_for_test(), live);
        for (const u64 rcx : {u64{0}, u64{1}}) {
            const CpuState cpu = run(rcx);
            EXPECT_EQ(cpu.rip, cont) << "the stale continuation ran";
            EXPECT_EQ(cpu.gpr.rax, rcx != 0 ? 7u : 40u);
        }
    }
}

// The first part's stack loads share one check under a lease on the memory
// map (emit_span_proof_lease). A writer waits for the lease, so no way out of
// the trace may keep it: the next block can call a host API that blocks. The
// side exit is emitted behind the last part, and so is the continuation's end.
//   outer: mov rax,[rsp+8] ; mov [rbx],rax ; mov rdx,[rsp+16]
//          test ecx,ecx ; je x ; call f          cont: lea rsi,[rdx+1] ; jmp y
class JitCallContLeaseTest : public WithoutStackWindow<JitCallContInlineTest> {};

TEST_F(JitCallContLeaseTest, EveryWayOutOfATraceDropsItsProofLease) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    IrTier0FirstCompile stencils;
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300, y = kCode64 + 0x400;
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});  // mov eax,7 ; ret
    const std::vector<u8> loads = {
        0x48, 0x8B, 0x44, 0x24, 0x08, 0x48, 0x89, 0x03,
        0x48, 0x8B, 0x54, 0x24, 0x10, 0x85, 0xC9};
    const GuestAddr je = kCode64 + loads.size(), call = je + 6, cont = call + 5;
    std::vector<u8> to_x = rel5(0x84, je + 1, x);
    to_x.insert(to_x.begin(), 0x0F);
    place(jit, cont, cat({{0x48, 0x8D, 0x72, 0x01}, rel5(0xE9, cont + 4, y)}),
          /*compile=*/false);
    const u64 before = JitCompiler::inline_cont_registered_for_test();
    CompiledBlock* const outer =
        place(jit, kCode64, cat({loads, to_x, rel5(0xE8, call, f)}));
    ASSERT_NE(outer, nullptr);
    ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 1);

    const auto* words = static_cast<const u32*>(outer->code);
    const auto count = [&](u32 word) {
        const u32* const cold = words + outer->cold_offset / sizeof(u32);
        return std::count(words, words + outer->code_size / sizeof(u32), word) +
               (outer->cold_size == 0
                    ? 0
                    : std::count(cold, cold + outer->cold_size / sizeof(u32), word));
    };
    constexpr u32 held = static_cast<u32>(offsetof(JitContext, linear_proof_lease_held)) >> 2;
    ASSERT_EQ(count(arm64::str_w_uoff(17, REG_JIT_CTX, held)), 1) << "one lease is taken";
    EXPECT_GE(count(arm64::str_w_uoff(31, REG_JIT_CTX, held)), 3)
        << "the CALL, the side exit and the continuation's end each drop it";

    ASSERT_TRUE(m_memory->write_u64(kStack + 8, 40));
    ASSERT_TRUE(m_memory->write_u64(kStack + 16, 2));
    const u64 leases = *m_memory->linear_proof_lease_counter();
    for (const u64 rcx : {u64{0}, u64{1}}) {
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rbx = kData64;
        cpu.gpr.rcx = rcx;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.rip, rcx != 0 ? y : x);
        EXPECT_EQ(cpu.gpr.rax, rcx != 0 ? 7u : 40u);
        EXPECT_EQ(cpu.gpr.rdx, 2u);
        EXPECT_EQ(cpu.gpr.rsp, kStack);
        EXPECT_EQ(m_memory->read_u64(kData64).value(), 40u);
        EXPECT_EQ(*m_memory->linear_proof_lease_counter(), leases);
    }
}

// A small function runs inside its caller's trace. Its CALL and RET still push
// and pop: the return address is in guest memory, and a function that changes
// it returns where it says. A write to the function is seen by the next call.
//   outer: call f ; add rax,rdx ; jmp x          f: call g ; inc rax ; ret
//   g: mov eax,7 ; test ecx,ecx ; je +4 ; mov [rsp],rbx ; ret
TEST_F(JitCallContInlineTest, SmallFunctionsRunInsideTheirCallersTrace) {
    ContChain chain{/*inline_callees=*/true};
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    report_writes();
    u32 round = 0;
    for (const bool tier1 : {false, true}) {
        for (const bool backward : {false, true}) {
            SCOPED_TRACE(std::string(tier1 ? "tier 1" : "stencils") +
                         (backward ? ", functions below the caller" : ""));
            std::optional<IrTier1FirstCompile> ir;
            std::optional<IrTier0FirstCompile> stencils;
            if (tier1) ir.emplace();
            else stencils.emplace();
            const GuestAddr page = kCode64 + 0x800 * round++;
            const GuestAddr base = page + (backward ? 0x400 : 0);
            const GuestAddr f = page + 0x200, g = page + 0x240;
            const GuestAddr x = page + 0x600, other = page + 0x700;
            JitCompiler jit(*m_memory);
            jit.set_block_cache(m_cache.get());
            const auto g_code = [](u8 value) {
                return std::vector<u8>{0xB8, value, 0x00, 0x00, 0x00, 0x85, 0xC9,
                                       0x74, 0x04, 0x48, 0x89, 0x1C, 0x24, 0xC3};
            };
            place(jit, g, g_code(7));
            place(jit, f + 5, {0x48, 0xFF, 0xC0, 0xC3}, /*compile=*/false);
            place(jit, f, rel5(0xE8, f, g));
            place(jit, base + 5, cat({{0x48, 0x01, 0xD0}, rel5(0xE9, base + 8, x)}),
                  /*compile=*/false);
            const u64 before = JitCompiler::inline_cont_registered_for_test();
            CompiledBlock* const placed = place(jit, base, rel5(0xE8, base, f));
            ASSERT_NE(placed, nullptr);
            CompiledBlock outer = *placed;  // the next compile reuses the record
            ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 4)
                << "f, g, the rest of f and the rest of the caller";
            const auto run = [&](u64 rcx) {
                jit.invalidate_return_predictors_for_test();
                CpuState cpu = cpu64(0);
                cpu.gpr.rsp = kStack;
                cpu.gpr.rcx = rcx;
                cpu.gpr.rdx = 100;
                cpu.gpr.rbx = other;
                EXPECT_EQ(execute_like_dispatcher(jit, outer, cpu),
                          JitExecResult::Continue);
                return cpu;
            };
            CpuState cpu = run(0);
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rax, 108u);
            EXPECT_EQ(cpu.gpr.rsp, kStack);
            EXPECT_EQ(m_memory->read_u64(kStack - 8).value(), base + 5);
            EXPECT_EQ(m_memory->read_u64(kStack - 16).value(), f + 5);
            cpu = run(1);
            EXPECT_EQ(cpu.rip, other) << "g changed its return address";
            EXPECT_EQ(cpu.gpr.rax, 7u);
            EXPECT_EQ(cpu.gpr.rsp, kStack - 8);

            const std::vector<u8> changed = g_code(9);
            ASSERT_TRUE(m_memory->write_bytes(g, changed.data(), changed.size()));
            cpu = run(0);
            EXPECT_EQ(cpu.rip, g) << "the stale function ran";
            EXPECT_EQ(cpu.gpr.rsp, kStack - 16);
            place(jit, g, changed);
            cpu = run(0);
            for (int hops = 0; cpu.rip != x && hops < 8; ++hops) {
                BasicBlock* block = m_cache->lookup(cpu.rip);
                if (block == nullptr) {
                    ASSERT_TRUE(cpu.rip == f + 5 || cpu.rip == base + 5) << cpu.rip;
                    std::vector<u8> code(cpu.rip == f + 5 ? 4 : 8);
                    ASSERT_TRUE(m_memory->read_bytes(cpu.rip, code.data(), code.size()));
                    place(jit, cpu.rip, code);
                    block = m_cache->lookup(cpu.rip);
                    ASSERT_NE(block, nullptr);
                }
                CompiledBlock compiled = compiled_from_cache(*block);
                EXPECT_EQ(execute_like_dispatcher(jit, compiled, cpu),
                          JitExecResult::Continue);
            }
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rax, 110u);
            EXPECT_EQ(cpu.gpr.rsp, kStack);
        }
    }
}

// VITREO_JIT_JUMP_INLINE: the target of a JMP rel that has run is the next
// part of the trace. A write to it leads to the ordinary jump, and a loop
// closed through it still returns to the dispatcher.
//   base: add rax,rdx ; jmp t     t: inc rax ; dec ecx ; jnz base ; x:
TEST_F(JitCallContInlineTest, JumpTargetsRunInsideTheTrace) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    report_writes();
    u32 round = 0;
    for (const bool tier1 : {false, true}) {
        for (const bool backward : {false, true}) {
            SCOPED_TRACE(std::string(tier1 ? "tier 1" : "stencils") +
                         (backward ? ", target below" : ""));
            std::optional<IrTier1FirstCompile> ir;
            std::optional<IrTier0FirstCompile> stencils;
            if (tier1) ir.emplace();
            else stencils.emplace();
            const GuestAddr page = kCode64 + 0x1000 * round++;
            const GuestAddr base = page + (backward ? 0x800 : 0);
            const GuestAddr t = page + 0x400, past = page + 0xC00;
            // The target ends at its backward JNZ; a forward one it runs past.
            const GuestAddr x = backward ? past : t + 11;
            JitCompiler jit(*m_memory);
            jit.set_block_cache(m_cache.get());
            const auto t_code = [&](u8 modrm) {
                std::vector<u8> code{0x48, 0xFF, modrm, 0xFF, 0xC9, 0x0F, 0x85};
                const u32 disp = static_cast<u32>(base - (t + 11));
                for (u32 b = 0; b < 4; ++b) code.push_back(static_cast<u8>(disp >> (8 * b)));
                return cat({code, rel5(0xE9, t + 11, past)});
            };
            place(jit, t, t_code(0xC0));
            const u64 before = JitCompiler::inline_cont_registered_for_test();
            CompiledBlock* const placed =
                place(jit, base, cat({{0x48, 0x01, 0xD0}, rel5(0xE9, base + 3, t)}));
            ASSERT_NE(placed, nullptr);
            ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 1);
            const CompiledBlock outer = *placed;
            const auto run = [&](u64 rcx, u32 most) {
                CpuState cpu = cpu64(0);
                cpu.rip = base;
                cpu.gpr.rcx = rcx;
                cpu.gpr.rdx = 100;
                u32 runs = 0;
                for (; cpu.rip != x && runs < most; ++runs) {
                    CompiledBlock compiled =
                        cpu.rip == base ? outer : compiled_from_cache(*m_cache->lookup(t));
                    EXPECT_EQ(execute_like_dispatcher(jit, compiled, cpu),
                              JitExecResult::Continue);
                }
                return std::pair{cpu, runs};
            };
            auto [cpu, runs] = run(1, 1);
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rax, 101u);
            std::tie(cpu, runs) = run(20'000, 20'000);
            EXPECT_EQ(cpu.rip, x);
            EXPECT_EQ(cpu.gpr.rax, 2'020'000u);
            EXPECT_GT(runs, 1u) << "20,000 turns without a safepoint";

            const std::vector<u8> changed = t_code(0xC8);  // dec rax
            ASSERT_TRUE(m_memory->write_bytes(t, changed.data(), changed.size()));
            std::tie(cpu, runs) = run(1, 1);
            EXPECT_EQ(cpu.rip, t) << "the stale target ran";
            EXPECT_EQ(cpu.gpr.rax, 100u);
        }
    }
}

// A guest write to the continuation's bytes fails it closed: its first word
// branches to the ordinary continuation, which publishes the return RIP and
// leaves for the (re-decoded) block there.
TEST_F(JitCallContInlineTest, WriteToContinuationBytesFailsItClosed) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300;
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    const auto cont = [&](u8 imm) {
        return cat({{0x48, 0x89, 0xC2, 0x48, 0x83, 0xC2, imm}, rel5(0xE9, kCode64 + 12, x)});
    };
    place(jit, kCode64 + 5, cont(1), false);
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, f));
    ASSERT_NE(outer, nullptr);
    const usize live = JitCompiler::inline_cont_live_for_test();
    ASSERT_GE(live, 1u);
    auto run = [&]() {
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rdx = 0x1234;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        return cpu;
    };
    CpuState cpu = run();
    EXPECT_EQ(cpu.gpr.rdx, 8u);
    EXPECT_EQ(cpu.rip, x);

    // add rdx,1 -> add rdx,2, reported as an executable write would be.
    place(jit, kCode64 + 5, cont(2), false);
    (void)JitCompiler::unlink_written_for_test(kCode64 + 11, 1);
    EXPECT_LT(JitCompiler::inline_cont_live_for_test(), live);
    cpu = run();
    EXPECT_EQ(cpu.gpr.rax, 7u);
    EXPECT_EQ(cpu.gpr.rdx, 0x1234u) << "the stale continuation ran";
    EXPECT_EQ(cpu.rip, kCode64 + 5) << "expected the ordinary continuation's exit";
    EXPECT_EQ(cpu.gpr.rsp, kStack);
}

// A part that is one JMP begins with the slot of its direct link, and linking
// rewrites that slot's first word. The part still fails closed when its bytes
// change: a stub whose jump is patched in place goes to the new target.
//   outer: call f ; jmp x     f: mov eax,7 ; ret     x: mov edx,1 ; jmp out
TEST_F(JitCallContInlineTest, WriteToALoneLinkedJumpFailsItClosed) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links() || !JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::JmpRel)) {
        GTEST_SKIP() << "direct links are disabled";
    }
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300, y = kCode64 + 0x380,
                    out = kCode64 + 0x400;
    const std::vector<std::vector<u8>> before_the_jump = {{}, {0x90}, {0x90, 0x66, 0x90}};
    for (const std::vector<u8>& nops : before_the_jump) {
        SCOPED_TRACE(nops.size());
        JitCompiler jit(*m_memory);
        jit.set_block_cache(m_cache.get());
        place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
        const GuestAddr jump = kCode64 + 5 + nops.size();
        place(jit, kCode64 + 5, cat({nops, rel5(0xE9, jump, x)}), /*compile=*/false);
        const u64 parts = JitCompiler::inline_cont_registered_for_test();
        CompiledBlock* const compiled = place(jit, kCode64, rel5(0xE8, kCode64, f));
        ASSERT_NE(compiled, nullptr);
        CompiledBlock outer = *compiled;  // the next compile reuses the object
        ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), parts + 1);
        const auto run = [&] {
            jit.invalidate_return_predictors_for_test();
            CpuState cpu = cpu64(0);
            cpu.gpr.rsp = kStack;
            cpu.gpr.rdx = 0x1234;
            EXPECT_EQ(execute_like_dispatcher(jit, outer, cpu), JitExecResult::Continue);
            return cpu;
        };
        EXPECT_EQ(run().rip, x);
        place(jit, x, cat({{0xBA, 1, 0, 0, 0}, rel5(0xE9, x + 5, out)}));
        CpuState cpu = run();
        EXPECT_EQ(cpu.gpr.rdx, 1u) << "the jump was not linked to its target";
        EXPECT_EQ(cpu.rip, out);

        place(jit, jump, rel5(0xE9, jump, y), /*compile=*/false);
        (void)JitCompiler::unlink_written_for_test(jump + 1, 4);
        cpu = run();
        EXPECT_EQ(cpu.gpr.rdx, 0x1234u) << "the stale jump ran";
        EXPECT_EQ(cpu.rip, kCode64 + 5);
        (void)JitCompiler::unlink_written_for_test(kCode64, 0x1000);
        m_cache->invalidate_range(kCode64, 0x1000);
    }
}

// A link-generation bump (lost write history) fails every inline
// continuation closed.
TEST_F(JitCallContInlineTest, LinkGenerationBumpFailsContinuationsClosed) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300;
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    place(jit, kCode64 + 5,
          cat({{0x48, 0x89, 0xC2}, rel5(0xE9, kCode64 + 8, x)}), false);
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, f));
    ASSERT_NE(outer, nullptr);
    ASSERT_GE(JitCompiler::inline_cont_live_for_test(), 1u);
    JitCompiler::bump_link_generation_for_test();
    EXPECT_EQ(JitCompiler::inline_cont_live_for_test(), 0u);
}

// A write to code that is part of a trace fails that part closed and takes back
// the Jcc edges into the written code. Edges into other code stay: a program
// that patches one function must not lose every direct edge it has.
TEST_F(JitCallContInlineTest, WriteToAPartKeepsJccEdgesIntoOtherCode) {
    ContChain chain;
    LinkOn link;
    struct RetargetOn {  // the first compile is the optimizing tier, as hot code is
        RetargetOn() { set(1, 1, 0); }
        ~RetargetOn() { set(-1, -1, -1); }
        static void set(int cold, int retarget, int threshold) {
            JitCompiler::set_cold_residency_for_test(cold);
            JitCompiler::set_jcc_retarget_for_test(retarget);
            JitCompiler::set_ir_tier_threshold_for_test(threshold);
        }
    } retarget;
    if (!native_call_links() ||
        !JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::MidJcc)) {
        GTEST_SKIP() << "direct links are disabled";
    }
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr written = kCode64 + 0x200, other = kCode64 + 0x300,
                    out = kCode64 + 0x400;
    // test ecx,ecx ; jne target ; lea rdx,[rdx+1] ; jmp out: the flags live on
    // past the block, so the taken edge has no record to make on the way.
    const auto branch_to = [&](GuestAddr at, GuestAddr target) {
        const u32 d = static_cast<u32>(target - (at + 8));
        return cat({{0x85, 0xC9, 0x0F, 0x85, static_cast<u8>(d), static_cast<u8>(d >> 8),
                     static_cast<u8>(d >> 16), static_cast<u8>(d >> 24),
                     0x48, 0x8D, 0x52, 0x01},
                    rel5(0xE9, at + 12, out)});
    };
    const auto undos = [] { return JitCompiler::cold_residency_stats().retarget_undos; };
    place(jit, written, cat({{0xFF, 0xC3}, rel5(0xE9, written + 2, out)}));
    place(jit, other, cat({{0xFF, 0xC6}, rel5(0xE9, other + 2, out)}));
    place(jit, kCode64, branch_to(kCode64, written));
    place(jit, kCode64 + 0x40, branch_to(kCode64 + 0x40, other));
    const u64 parts = JitCompiler::inline_cont_registered_for_test();
    place(jit, kCode64 + 0x80, cat({{0xFF, 0xC0}, rel5(0xE9, kCode64 + 0x82, written)}));
    ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), parts + 1);

    const u64 before = undos();
    (void)JitCompiler::unlink_written_for_test(written, 1);
    const u64 into_written = undos() - before;
    EXPECT_GE(into_written, 1u) << "no Jcc edge led to the written code";
    (void)JitCompiler::unlink_written_for_test(other, 1);
    EXPECT_GE(undos() - before - into_written, 1u)
        << "the edge into other code was already taken back";
}

// The CALL ends a page and its continuation starts the next one, which holds
// no other translation. A store there is still reported: the inline copy marks
// its page as holding translated code, and unmarks it once it is gone.
TEST_F(JitCallContInlineTest, StoreIntoContinuationOnItsOwnPageFailsItClosed) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    report_writes();
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300;
    const GuestAddr next = kCode64 + 0x1000, call = next - 5;
    place(jit, f, {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3});
    // mov rdx,rax ; add rdx,1 ; jmp x
    place(jit, next, cat({{0x48, 0x89, 0xC2, 0x48, 0x83, 0xC2, 0x01}, rel5(0xE9, next + 7, x)}),
          false);
    ASSERT_FALSE(m_memory->jit_code_pages_overlap(next, 1));
    const usize live = JitCompiler::inline_cont_live_for_test();
    CompiledBlock* outer = place(jit, call, rel5(0xE8, call, f));
    ASSERT_NE(outer, nullptr);
    ASSERT_EQ(JitCompiler::inline_cont_live_for_test(), live + 1);
    ASSERT_TRUE(m_memory->jit_code_pages_overlap(next, 1));

    ASSERT_TRUE(m_memory->write_u8(next + 6, 2));
    EXPECT_EQ(JitCompiler::inline_cont_live_for_test(), live);
    jit.invalidate_return_predictors_for_test();
    CpuState cpu = cpu64(0);
    cpu.rip = call;
    cpu.gpr.rsp = kStack;
    cpu.gpr.rdx = 0x1234;
    EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
    EXPECT_EQ(cpu.gpr.rdx, 0x1234u) << "the stale continuation ran";
    EXPECT_EQ(cpu.rip, next);

    JitCompiler::bump_link_generation_for_test();
    EXPECT_FALSE(m_memory->jit_code_pages_overlap(next, 1));
}

// The callee overwrites its return address: the RET goes there, never to
// the inline continuation of the CALL.
TEST_F(JitCallContInlineTest, ModifiedReturnAddressBypassesContinuation) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr f = kCode64 + 0x200, x = kCode64 + 0x300, y = kCode64 + 0x380;
    // f: lea rcx,[rip+(y - (f+7))] ; mov [rsp],rcx ; ret
    const i32 d = static_cast<i32>(y - (f + 7));
    place(jit, f, {0x48, 0x8D, 0x0D, static_cast<u8>(d), static_cast<u8>(d >> 8),
                   static_cast<u8>(d >> 16), static_cast<u8>(d >> 24),
                   0x48, 0x89, 0x0C, 0x24, 0xC3});
    place(jit, kCode64 + 5,
          cat({{0x48, 0xC7, 0xC2, 0x55, 0x00, 0x00, 0x00}, rel5(0xE9, kCode64 + 12, x)}),
          false);  // mov rdx,0x55 ; jmp x
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, f));
    ASSERT_NE(outer, nullptr);
    for (int round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        cpu.gpr.rdx = 1;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.rip, y);
        EXPECT_EQ(cpu.gpr.rdx, 1u) << "the CALL's continuation ran";
        EXPECT_EQ(cpu.gpr.rsp, kStack);
    }
}

// longjmp-style unwind: inner discards mid's frame and returns straight to
// outer's return site, which is an inline continuation; mid's own inline
// continuation never runs.
TEST_F(JitCallContInlineTest, SkippedFrameReturnsToOuterContinuation) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr mid = kCode64 + 0x100, inner = kCode64 + 0x200, x = kCode64 + 0x380;
    // inner: mov eax,7 ; add rsp,8 ; ret
    place(jit, inner, {0xB8, 0x07, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC4, 0x08, 0xC3});
    // mid: call inner ; (cont) mov eax,0x99 ; ret
    place(jit, mid + 5, {0xB8, 0x99, 0x00, 0x00, 0x00, 0xC3}, false);
    place(jit, mid, rel5(0xE8, mid, inner));
    // outer: call mid ; (cont) mov rdx,rax ; jmp x
    place(jit, kCode64 + 5, cat({{0x48, 0x89, 0xC2}, rel5(0xE9, kCode64 + 8, x)}), false);
    CompiledBlock* outer = place(jit, kCode64, rel5(0xE8, kCode64, mid));
    ASSERT_NE(outer, nullptr);
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.gpr.rsp = kStack;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.gpr.rax, 7u);
        EXPECT_EQ(cpu.gpr.rdx, 7u);
        EXPECT_EQ(cpu.gpr.rsp, kStack);
        EXPECT_EQ(cpu.rip, x);
    }
}

// Recursion whose frames span more than the shadow table (1024 slots of 8
// bytes): slots wrap, every return still resumes the right continuation
// (inline or through L1). 32-byte frames keep the chain inside one hop budget.
//   R:     test ecx,ecx ; jz L ; dec ecx ; sub rsp,24 ; call R   (one trace)
//   R+15:  add rsp,24 ; inc eax ; ret                            (continuation)
//   L:     ret
TEST_F(JitCallContInlineTest, DeepRecursionReturnsThroughEveryFrame) {
    ContChain chain;
    LinkOn link;
    // The whole recursion must run inside one dispatch. Test memory is not
    // image code, whose default is tier 0 first: its 64th entry would ask
    // for a tier-up and leave to the dispatcher mid-chain. IR first.
    JitCompiler::set_ir_tier_threshold_for_test(1);
    struct TierRestore {
        ~TierRestore() { JitCompiler::set_ir_tier_threshold_for_test(-1); }
    } tier_restore;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr r = kCode64 + 0x600, outer_at = kCode64 + 0x700,
                    x = kCode64 + 0x7F0;
    place(jit, r + 22, {0xC3});
    place(jit, r + 15, {0x48, 0x83, 0xC4, 0x18, 0xFF, 0xC0, 0xC3});
    place(jit, r, cat({{0x85, 0xC9, 0x74, 0x12, 0xFF, 0xC9, 0x48, 0x83, 0xEC, 0x18},
                       rel5(0xE8, r + 10, r)}));
    // outer: mov ecx,N ; xor eax,eax ; call R ; (cont) jmp x
    constexpr u32 kDepth = 300;
    // Compiled as well: the outer return can miss its wrapped slot.
    place(jit, outer_at + 12, rel5(0xE9, outer_at + 12, x));
    CompiledBlock* outer = place(
        jit, outer_at,
        cat({{0xB9, static_cast<u8>(kDepth), static_cast<u8>(kDepth >> 8), 0x00, 0x00,
              0x31, 0xC0},
             rel5(0xE8, outer_at + 7, r)}));
    ASSERT_NE(outer, nullptr);
    {
        jit.invalidate_return_predictors_for_test();
        CpuState cpu = cpu64(0);
        cpu.rip = outer_at;
        cpu.gpr.rsp = kStack + 0x1000;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.rip, x);
        EXPECT_EQ(cpu.gpr.rax, kDepth);
        EXPECT_EQ(cpu.gpr.rcx, 0u);
        EXPECT_EQ(cpu.gpr.rsp, kStack + 0x1000);
    }
}

// setjmp/longjmp: SJ saves its return RIP and caller RSP and returns 0;
// G, two native frames deeper, restores RSP and JMPs (not RETs) to the saved
// RIP with eax = 1. The abandoned F/G shadow entries stay behind and are
// reused by the next rounds (no predictor wipe between rounds).
//   M:    call SJ          M+5: test eax,eax ; jnz D     M+9: call F
//   SJ:   mov r8,[rsp] ; lea r9,[rsp+8] ; xor eax,eax ; ret
//   F:    call G           G: mov eax,1 ; mov rsp,r9 ; jmp r8
//   D:    mov rdx,rax ; jmp X
TEST_F(JitCallContInlineTest, LongjmpPastNativeFramesResumesAtSetjmpSite) {
    ContChain chain;
    LinkOn link;
    if (!native_call_links()) GTEST_SKIP() << "CALL rel direct links are disabled";
    JitCompiler jit(*m_memory);
    jit.set_block_cache(m_cache.get());
    const GuestAddr m = kCode64 + 0x900, d = m + 0x40, sj = m + 0x100,
                    f = m + 0x200, g = m + 0x280, x = m + 0x3F0;
    place(jit, d, cat({{0x48, 0x89, 0xC2}, rel5(0xE9, d + 3, x)}));
    place(jit, sj, {0x4C, 0x8B, 0x04, 0x24, 0x4C, 0x8D, 0x4C, 0x24, 0x08,
                    0x31, 0xC0, 0xC3});
    place(jit, g, {0xB8, 0x01, 0x00, 0x00, 0x00, 0x4C, 0x89, 0xCC, 0x41, 0xFF, 0xE0});
    place(jit, f + 5, {0xC3}, false);
    place(jit, f, rel5(0xE8, f, g));
    place(jit, m + 14, rel5(0xE9, m + 14, x), false);
    place(jit, m + 9, rel5(0xE8, m + 9, f));
    place(jit, m + 5, {0x85, 0xC0, 0x75, static_cast<u8>(d - (m + 9))});
    CompiledBlock* outer = place(jit, m, rel5(0xE8, m, sj));
    ASSERT_NE(outer, nullptr);
    jit.invalidate_return_predictors_for_test();
    for (int round = 0; round < 4; ++round) {
        SCOPED_TRACE(round);
        CpuState cpu = cpu64(0);
        cpu.rip = m;
        cpu.gpr.rsp = kStack;
        EXPECT_EQ(execute_like_dispatcher(jit, *outer, cpu), JitExecResult::Continue);
        EXPECT_EQ(cpu.rip, x);
        EXPECT_EQ(cpu.gpr.rax, 1u);
        EXPECT_EQ(cpu.gpr.rdx, 1u) << "longjmp did not resume at the setjmp site";
        EXPECT_EQ(cpu.gpr.r8, m + 5);
        EXPECT_EQ(cpu.gpr.rsp, kStack);
    }
}

}  // namespace
}  // namespace vitreo::cpu::jit::test
