// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT execution tests: the x64 indirect-target inline cache
// (VITREO_JIT_RET_IC). RET / CALL r/m / JMP r/m tails probe a per-thread
// {guest_rip, host_link} set chosen from the tail's own RIP before L1. Every
// test runs with the cache on and off and expects the same architectural
// result; the "on" arm also checks the cache really filled, so a test cannot
// pass by never reaching the new path.

#include "jit_exec_test_fixture.hpp"
#include "ir_tier1_first_compile.hpp"

#include <map>

namespace {

struct IndIcMode {
    explicit IndIcMode(int on) { JitCompiler::set_ind_ic_for_test(on); }
    ~IndIcMode() { JitCompiler::set_ind_ic_for_test(-1); }
};

class JitRetIcTest : public JitExecTest {
protected:
    // The per-site table (set_ind_ic_for_test) is the stencil tails'; tier-1
    // IR tails have their own, VITREO_JIT_IR_IND_IC.
    vitreo::cpu::jit::test::IrTier0FirstCompile m_tier0;
    std::map<const JitCompiler*, std::map<GuestAddr, CompiledBlock*>> m_compiled;

    void publish64(BlockCache& cache, JitCompiler& jit, GuestAddr address,
                   const std::vector<u8>& code) {
        BasicBlock block = build_block64_at(address, code.data(), code.size());
        BasicBlock* cached = cache.insert(std::move(block));
        ASSERT_NE(cached, nullptr);
        CompiledBlock* compiled = jit.compile(*cached);
        ASSERT_NE(compiled, nullptr);
        publish_compiled(*cached, *compiled);
        ASSERT_NE(cache.lookup(address), nullptr);
        m_compiled[&jit][address] = compiled;
    }

    JitExecResult run_from(JitCompiler& jit, BlockCache& cache,
                           GuestAddr start) {
        EXPECT_NE(cache.lookup(start), nullptr);
        auto& blocks = m_compiled[&jit];
        auto it = blocks.find(start);
        EXPECT_NE(it, blocks.end());
        if (it == blocks.end()) return JitExecResult::Continue;
        CompiledBlock* compiled = it->second;
        m_cpu->rip = start;
        return test::execute_like_dispatcher(jit, *compiled, *m_cpu);
    }
};

// rel32 for a CALL/JMP whose next RIP is `next`.
std::vector<u8> rel32(u8 opcode, u64 next, u64 target) {
    const u32 d = static_cast<u32>(static_cast<i64>(target) - static_cast<i64>(next));
    return {opcode, static_cast<u8>(d), static_cast<u8>(d >> 8),
            static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
}

}  // namespace

// One RET site returning to three call sites in turn (more than the two
// entries of a set), 50 times: every return must land on its own caller.
TEST_F(JitRetIcTest, PolymorphicReturnSitesReturnToTheirCallers) {
    JitLinkGuard link_guard;
    for (int on : {1, 0}) {
        SCOPED_TRACE(on ? "ind_ic on" : "ind_ic off");
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);

        publish64(cache, jit, 0x3000, {0x83, 0xC0, 0x01, 0xC3});  // add eax,1; ret
        publish64(cache, jit, 0x1000, {0xB9, 0x32, 0x00, 0x00, 0x00});  // mov ecx,50
        publish64(cache, jit, 0x1005, rel32(0xE8, 0x100A, 0x3000));
        publish64(cache, jit, 0x100A, rel32(0xE8, 0x100F, 0x3000));
        publish64(cache, jit, 0x100F, rel32(0xE8, 0x1014, 0x3000));
        // dec ecx; jnz 0x1005
        publish64(cache, jit, 0x1014, {0xFF, 0xC9, 0x75, 0xED});
        publish64(cache, jit, 0x1018, {0x89, 0xC2});  // mov edx,eax

        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rdx = 0;
        // The dispatcher re-enters after each chain exit (hop budget).
        int entries = 0;
        GuestAddr rip = 0x1000;
        while (rip != 0x101A && entries < 64) {
            ASSERT_EQ(run_from(jit, cache, rip), JitExecResult::Continue);
            rip = m_cpu->rip;
            ++entries;
        }
        EXPECT_EQ(m_cpu->rip, 0x101Au);
        EXPECT_EQ(m_cpu->gpr.rax, 150u);
        EXPECT_EQ(m_cpu->gpr.rdx, 150u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        if (on) {
            EXPECT_GT(jit.ind_ic_live_entries_for_test(), 0u);
        } else {
            EXPECT_EQ(jit.ind_ic_live_entries_for_test(), 0u);
        }
        jit.set_block_cache(nullptr);
    }
}

// call [rbx+rsi*8] through a four-entry table, 30 times: a megamorphic call
// site (four targets, two entries) must reach each target in turn.
TEST_F(JitRetIcTest, PolymorphicIndirectCallSiteReachesEveryTarget) {
    JitLinkGuard link_guard;
    for (int on : {1, 0}) {
        SCOPED_TRACE(on ? "ind_ic on" : "ind_ic off");
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);

        const u8 adds[4] = {1, 2, 4, 8};
        for (int i = 0; i < 4; ++i) {
            const GuestAddr t = 0x3000 + 0x100 * i;
            publish64(cache, jit, t, {0x83, 0xC0, adds[i], 0xC3});  // add eax,k; ret
            ASSERT_TRUE(m_memory->write_u64(0x8000 + 8 * i, t));
        }
        publish64(cache, jit, 0x1000, {0xB9, 0x1E, 0x00, 0x00, 0x00});  // mov ecx,30
        publish64(cache, jit, 0x1005, {0xFF, 0x14, 0xF3});  // call [rbx+rsi*8]
        // inc esi; and esi,3; dec ecx; jnz 0x1005
        publish64(cache, jit, 0x1008,
                  {0xFF, 0xC6, 0x83, 0xE6, 0x03, 0xFF, 0xC9, 0x75, 0xF4});
        publish64(cache, jit, 0x1011, {0x89, 0xC7});  // mov edi,eax

        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rsi = 0;
        m_cpu->gpr.rdi = 0;
        m_cpu->gpr.rbx = 0x8000;
        int entries = 0;
        GuestAddr rip = 0x1000;
        while (rip != 0x1013 && entries < 64) {
            ASSERT_EQ(run_from(jit, cache, rip), JitExecResult::Continue);
            rip = m_cpu->rip;
            ++entries;
        }
        EXPECT_EQ(m_cpu->rip, 0x1013u);
        EXPECT_EQ(m_cpu->gpr.rax, 108u);
        EXPECT_EQ(m_cpu->gpr.rdi, 108u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        if (on) EXPECT_GT(jit.ind_ic_live_entries_for_test(), 0u);
        jit.set_block_cache(nullptr);
    }
}

// A warm entry for a RET site must not be used for a different return
// address: the callee rewrites [rsp] (an exception handler / longjmp
// resume, or PUSH+RET), and the cache must miss and go to the new target.
TEST_F(JitRetIcTest, MismatchedReturnAddressMissesWarmEntry) {
    JitLinkGuard link_guard;
    for (int on : {1, 0}) {
        SCOPED_TRACE(on ? "ind_ic on" : "ind_ic off");
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);

        // callee: mov [rsp],rax; ret
        publish64(cache, jit, 0x2000, {0x48, 0x89, 0x04, 0x24, 0xC3});
        publish64(cache, jit, 0x1005, {0xBA, 0x11, 0x00, 0x00, 0x00});  // mov edx,0x11
        publish64(cache, jit, 0x4000, {0xBA, 0x22, 0x00, 0x00, 0x00});  // mov edx,0x22
        publish64(cache, jit, 0x1000, rel32(0xE8, 0x1005, 0x2000));

        struct Step { u64 rax; u64 edx; u64 rip; };
        const Step steps[] = {
            {0x1005, 0x11, 0x100A}, {0x1005, 0x11, 0x100A},
            {0x4000, 0x22, 0x4005}, {0x1005, 0x11, 0x100A},
            {0x4000, 0x22, 0x4005},
        };
        for (const Step& s : steps) {
            m_cpu->init_long_mode();
            m_cpu->gpr.rsp = 0x10000;
            m_cpu->gpr.rax = s.rax;
            m_cpu->gpr.rdx = 0;
            ASSERT_EQ(run_from(jit, cache, 0x1000), JitExecResult::Continue);
            EXPECT_EQ(m_cpu->gpr.rdx, s.edx);
            EXPECT_EQ(m_cpu->rip, s.rip);
            EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        }
        if (on) EXPECT_GT(jit.ind_ic_live_entries_for_test(), 0u);
        jit.set_block_cache(nullptr);
    }
}

// longjmp-style unwind: C discards B's return address and returns straight
// to A's continuation, skipping B's. Repeated so the RET site is warm; the
// skipped continuation must never run and the stack must balance.
TEST_F(JitRetIcTest, LongjmpStyleUnwindSkipsIntermediateReturn) {
    JitLinkGuard link_guard;
    for (int on : {1, 0}) {
        SCOPED_TRACE(on ? "ind_ic on" : "ind_ic off");
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);

        publish64(cache, jit, 0x3000, {0x48, 0x83, 0xC4, 0x08, 0xC3});  // add rsp,8; ret
        publish64(cache, jit, 0x2000, rel32(0xE8, 0x2005, 0x3000));  // B: call C
        publish64(cache, jit, 0x2005, {0xBE, 0xAD, 0x0B, 0x00, 0x00, 0xC3});  // mov esi,0xbad; ret
        publish64(cache, jit, 0x1005, {0xBA, 0x77, 0x00, 0x00, 0x00});  // mov edx,0x77
        publish64(cache, jit, 0x1000, rel32(0xE8, 0x1005, 0x2000));  // A: call B
        // A RET site that returns to a pushed address nobody called:
        // push 0x5000; ret
        publish64(cache, jit, 0x4000, {0x68, 0x00, 0x50, 0x00, 0x00, 0xC3});
        publish64(cache, jit, 0x5000, {0xBF, 0x55, 0x00, 0x00, 0x00});  // mov edi,0x55

        for (int i = 0; i < 3; ++i) {
            m_cpu->init_long_mode();
            m_cpu->gpr.rsp = 0x10000;
            m_cpu->gpr.rdx = 0;
            m_cpu->gpr.rsi = 0;
            ASSERT_EQ(run_from(jit, cache, 0x1000), JitExecResult::Continue);
            EXPECT_EQ(m_cpu->gpr.rdx, 0x77u);
            EXPECT_EQ(m_cpu->gpr.rsi, 0u) << "skipped continuation ran";
            EXPECT_EQ(m_cpu->rip, 0x100Au);
            EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);

            m_cpu->gpr.rdi = 0;
            ASSERT_EQ(run_from(jit, cache, 0x4000), JitExecResult::Continue);
            EXPECT_EQ(m_cpu->gpr.rdi, 0x55u);
            EXPECT_EQ(m_cpu->rip, 0x5005u);
            EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        }
        jit.set_block_cache(nullptr);
    }
}

// Self-modifying code: once a warm entry's target block is rewritten, the
// cache must not send the RET to the old translation. The write goes through
// the executable-write observer (as a guest store does), which invalidates
// the block and drops this thread's predictors, the cache included.
TEST_F(JitRetIcTest, CodeWriteInvalidatesWarmEntry) {
    JitLinkGuard link_guard;
    for (int on : {1, 0}) {
        SCOPED_TRACE(on ? "ind_ic on" : "ind_ic off");
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);
        ASSERT_TRUE(m_memory->protect_region(0x1000, 0x5000,
                                             MemoryProtection::ReadWriteExecute));

        publish64(cache, jit, 0x3000, {0xC3});  // ret
        // The continuation lives on its own page so the write below leaves
        // the caller's and callee's translations alone.
        publish64(cache, jit, 0x2000, {0xBA, 0x11, 0x00, 0x00, 0x00});  // mov edx,0x11
        // caller: call 0x3000 with return address 0x2000 pushed by hand:
        // push 0x2000; jmp 0x3000
        std::vector<u8> caller = {0x68, 0x00, 0x20, 0x00, 0x00};
        const auto jmp = rel32(0xE9, 0x100A, 0x3000);
        caller.insert(caller.end(), jmp.begin(), jmp.end());
        publish64(cache, jit, 0x1000, caller);

        for (int i = 0; i < 2; ++i) {
            m_cpu->init_long_mode();
            m_cpu->gpr.rsp = 0x10000;
            m_cpu->gpr.rdx = 0;
            ASSERT_EQ(run_from(jit, cache, 0x1000), JitExecResult::Continue);
            EXPECT_EQ(m_cpu->gpr.rdx, 0x11u);
            EXPECT_EQ(m_cpu->rip, 0x2005u);
        }
        if (on) ASSERT_GT(jit.ind_ic_live_entries_for_test(), 0u);

        // mov edx,0x11 -> mov edx,0x22
        ASSERT_TRUE(m_memory->write_u8(0x2001, 0x22));
        EXPECT_EQ(cache.lookup(0x2000), nullptr)
            << "the code write did not invalidate the continuation";
        EXPECT_EQ(jit.ind_ic_live_entries_for_test(), 0u);

        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rdx = 0;
        ASSERT_EQ(run_from(jit, cache, 0x1000), JitExecResult::Continue);
        // The RET must leave for the dispatcher (nothing cached at 0x2000
        // any more), not run the stale mov edx,0x11.
        EXPECT_EQ(m_cpu->rip, 0x2000u);
        EXPECT_EQ(m_cpu->gpr.rdx, 0u);
        jit.set_block_cache(nullptr);
    }
}

// Shape: with the cache on the RET tail loads the table pointer; with it
// off the tail is the plain L1 probe and never names the table.
TEST_F(JitRetIcTest, RetTailProbesTableOnlyWhenOn) {
    JitLinkGuard link_guard;
    constexpr u32 ic_off = static_cast<u32>(offsetof(JitContext, ind_ic));
    const u32 load = arm64::ldr_x_uoff(5, REG_JIT_CTX, ic_off >> 3);
    const u8 code[] = {0xC3};
    for (int on : {1, 0}) {
        IndIcMode mode(on);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);
        BasicBlock block = build_block64_at(0x1000, code, sizeof(code));
        CompiledBlock* compiled = jit.compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_EQ(code_contains_word(*compiled, load), on != 0);
        jit.set_block_cache(nullptr);
    }
}

namespace {
struct IndIcAdaptMode {
    IndIcAdaptMode(int on, int bit) { JitCompiler::set_ind_ic_adapt_for_test(on, bit); }
    ~IndIcAdaptMode() { JitCompiler::set_ind_ic_adapt_for_test(-1, -1); }
};
}  // namespace

// VITREO_JIT_IND_IC_ADAPT: call [rbx+rsi*8] round-robin over four targets
// misses both entries of its set every time. With a 2^4 budget the site is
// patched to its IC-free L1 probe; every call must still reach its target
// (before and after the patch). With adaptation off nothing is patched.
TEST_F(JitRetIcTest, MegamorphicCallSiteIsDemotedAndKeepsDispatching) {
    JitLinkGuard link_guard;
    for (int adapt : {1, 0}) {
        SCOPED_TRACE(adapt ? "adapt on" : "adapt off");
        IndIcMode mode(1);
        IndIcAdaptMode adapt_mode(adapt, 4);
        BlockCache cache;
        JitCompiler jit(*m_memory);
        m_compiled.erase(&jit);
        jit.set_block_cache(&cache);

        const u8 adds[4] = {1, 2, 4, 8};
        for (int i = 0; i < 4; ++i) {
            const GuestAddr t = 0x3000 + 0x100 * i;
            publish64(cache, jit, t, {0x83, 0xC0, adds[i], 0xC3});  // add eax,k; ret
            ASSERT_TRUE(m_memory->write_u64(0x8000 + 8 * i, t));
        }
        publish64(cache, jit, 0x1000, {0xB9, 0xC8, 0x00, 0x00, 0x00});  // mov ecx,200
        publish64(cache, jit, 0x1005, {0xFF, 0x14, 0xF3});  // call [rbx+rsi*8]
        // inc esi; and esi,3; dec ecx; jnz 0x1005
        publish64(cache, jit, 0x1008,
                  {0xFF, 0xC6, 0x83, 0xE6, 0x03, 0xFF, 0xC9, 0x75, 0xF4});
        publish64(cache, jit, 0x1011, {0x89, 0xC7});  // mov edi,eax

        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rsi = 0;
        m_cpu->gpr.rdi = 0;
        m_cpu->gpr.rbx = 0x8000;
        const u64 demoted_before = JitCompiler::ind_ic_demotions_for_test();
        int entries = 0;
        GuestAddr rip = 0x1000;
        while (rip != 0x1013 && entries < 4096) {
            ASSERT_EQ(run_from(jit, cache, rip), JitExecResult::Continue);
            rip = m_cpu->rip;
            ++entries;
        }
        EXPECT_EQ(m_cpu->rip, 0x1013u);
        EXPECT_EQ(m_cpu->gpr.rax, 750u);
        EXPECT_EQ(m_cpu->gpr.rdi, 750u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        const u64 demoted = JitCompiler::ind_ic_demotions_for_test() - demoted_before;
        if (adapt) {
            EXPECT_GE(demoted, 1u) << "the megamorphic site was never demoted";
        } else {
            EXPECT_EQ(demoted, 0u);
        }
        jit.set_block_cache(nullptr);
    }
}

// withdraw_block_now (a cold-residency recompile) drops only the cache
// entries naming the withdrawn block; the other target's entry survives,
// and the next call to the withdrawn block still runs it.
TEST_F(JitRetIcTest, WithdrawPurgesOnlyTheWithdrawnBlocksEntries) {
    JitLinkGuard link_guard;
    IndIcMode mode(1);
    BlockCache cache;
    JitCompiler jit(*m_memory);
    m_compiled.erase(&jit);
    jit.set_block_cache(&cache);

    const GuestAddr t0 = 0x3000, t1 = 0x3100;
    publish64(cache, jit, t0, {0x83, 0xC0, 0x01, 0xC3});  // add eax,1; ret
    publish64(cache, jit, t1, {0x83, 0xC0, 0x02, 0xC3});  // add eax,2; ret
    ASSERT_TRUE(m_memory->write_u64(0x8000, t0));
    ASSERT_TRUE(m_memory->write_u64(0x8008, t1));
    publish64(cache, jit, 0x1000, {0xB9, 0x14, 0x00, 0x00, 0x00});  // mov ecx,20
    publish64(cache, jit, 0x1005, {0xFF, 0x14, 0xF3});  // call [rbx+rsi*8]
    // inc esi; and esi,1; dec ecx; jnz 0x1005
    publish64(cache, jit, 0x1008,
              {0xFF, 0xC6, 0x83, 0xE6, 0x01, 0xFF, 0xC9, 0x75, 0xF4});
    publish64(cache, jit, 0x1011, {0x89, 0xC7});  // mov edi,eax

    auto run_loop = [&]() {
        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rsi = 0;
        m_cpu->gpr.rbx = 0x8000;
        int entries = 0;
        GuestAddr rip = 0x1000;
        while (rip != 0x1013 && entries < 256) {
            ASSERT_EQ(run_from(jit, cache, rip), JitExecResult::Continue);
            rip = m_cpu->rip;
            ++entries;
        }
        EXPECT_EQ(m_cpu->rip, 0x1013u);
        EXPECT_EQ(m_cpu->gpr.rax, 30u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
    };
    run_loop();
    ASSERT_GT(jit.ind_ic_entries_tagged_for_test(t0), 0u);
    ASSERT_GT(jit.ind_ic_entries_tagged_for_test(t1), 0u);
    const usize live_before = jit.ind_ic_live_entries_for_test();

    ASSERT_TRUE(jit.withdraw_block_now_for_test(t0));
    EXPECT_EQ(jit.ind_ic_entries_tagged_for_test(t0), 0u);
    EXPECT_GT(jit.ind_ic_entries_tagged_for_test(t1), 0u)
        << "the withdrawal wiped entries of a block it did not withdraw";
    EXPECT_LT(jit.ind_ic_live_entries_for_test(), live_before);

    run_loop();
    jit.set_block_cache(nullptr);
}
