// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT execution tests -- VITREO_JIT_SHADOW_RET: native guest RET through a
// per-thread {guest return RIP, host continuation} ring in JitContext.

#include "jit_exec_test_fixture.hpp"
#include "ir_tier1_first_compile.hpp"

#include <cstdlib>
#include <string>

namespace {

class EnvGuard {
public:
    EnvGuard(const char* name, const char* value) : m_name(name) {
        if (const char* old = std::getenv(name)) {
            m_had = true;
            m_old = old;
        }
        if (value != nullptr) setenv(name, value, 1);
        else unsetenv(name);
    }
    ~EnvGuard() {
        if (m_had) setenv(m_name, m_old.c_str(), 1);
        else unsetenv(m_name);
    }
    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;

private:
    const char* m_name;
    bool m_had{false};
    std::string m_old;
};

/// NATIVE_CALLRET + SHADOW_RET on for every JitCompiler built in scope.
// The ring form: RSPIDX (on by default) explicitly off.
struct ShadowRetOn {
    EnvGuard native{"VITREO_JIT_NATIVE_CALLRET", "1"};
    // Arena blocks: the chain is translation images only by default.
    EnvGuard arena{"VITREO_JIT_NATIVE_CALLRET_ARENA", "1"};
    EnvGuard shadow{"VITREO_JIT_SHADOW_RET", "1"};
    EnvGuard ring_form{"VITREO_JIT_SHADOW_RSPIDX", "0"};
};

bool contains_word(const CompiledBlock& block, u32 word) {
    const auto* words = static_cast<const u32*>(block.code);
    const usize count = block.code_size / sizeof(u32);
    for (usize i = 0; i < count; ++i) {
        if (words[i] == word) return true;
    }
    return false;
}

bool clear_pop_enabled() {
    const char* v = std::getenv("VITREO_JIT_SHADOW_RET_CLEAR_POP");
    return v != nullptr && std::string(v) != "0";
}

const u32 kShadowTopLoad =
    arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_SHADOW_RET_TOP >> 3);
const u32 kSpFrameCheck =
    arm64::ldp_x_off(3, 4, 31, kNativeCallGuestRipOffset / sizeof(u64));

}  // namespace

#define SHADOW_RET_PROLOGUE()                                               \
    if (const char* v = std::getenv("VITREO_JIT_SHADOW_RSPIDX");             \
        v != nullptr && std::string(v) != "0") {                            \
        GTEST_SKIP() << "ring-form test (VITREO_JIT_SHADOW_RSPIDX forced)";  \
    }                                                                       \
    ShadowRetOn shadow_on;                                                  \
    JitLinkGuard link_guard;                                                \
    BlockCache cache;                                                       \
    JitCompiler jit(*m_memory);                                             \
    jit.set_block_cache(&cache);                                            \
    if (!JitCompiler::link_edge_enabled(JitCompiler::LinkEdge::CallRel)) {  \
        GTEST_SKIP() << "CALL rel direct links are disabled";               \
    }                                                                       \
    auto publish64 = [&](GuestAddr address, const u8* code, usize length) { \
        BasicBlock block = build_block64_at(address, code, length);         \
        BasicBlock* cached = cache.insert(std::move(block));                \
        EXPECT_NE(cached, nullptr);                                         \
        CompiledBlock* compiled = jit.compile(*cached);                     \
        EXPECT_NE(compiled, nullptr);                                       \
        jit.publish_compiled_block(*cached, *compiled);                     \
        return cached;                                                      \
    }

// The match path: the caller's BL lands on the callee's pad, which pushes one
// ring entry; the callee's RET finds it, pops it and returns natively. The
// guest-visible result is the ordinary CALL/RET's, and no host-stack frame
// check is emitted.
TEST_F(JitExecTest, ShadowRetRoundTripPushesAndPopsOneEntry) {
    SHADOW_RET_PROLOGUE();
    const u8 continuation[] = {0x48, 0x89, 0xC2};  // mov rdx,rax
    const u8 callee[] = {
        0xB8, 0x2A, 0x00, 0x00, 0x00,  // mov eax,42
        0xC3,                          // ret
    };
    const u8 caller[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};  // call 0x2000
    publish64(0x1005, continuation, sizeof(continuation));
    BasicBlock* target = publish64(0x2000, callee, sizeof(callee));
    BasicBlock* source = publish64(0x1000, caller, sizeof(caller));
    ASSERT_NE(target->compiled_call_code, nullptr);
    const CompiledBlock callee_code = compiled_from_cache(*target);
    EXPECT_TRUE(contains_word(callee_code, kShadowTopLoad))
        << "the callee's RET carries no shadow-ring check";
    EXPECT_FALSE(contains_word(callee_code, kSpFrameCheck))
        << "the shadow form must not inspect host-stack frames";

    const u64* const top0 = jit.shadow_ret_top_for_test();
    ASSERT_NE(top0, nullptr);
    CompiledBlock caller_code = compiled_from_cache(*source);
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rdx = 0;
        m_cpu->rip = 0x1000;
        m_cpu->flags.rflags = 0x8D7u;
        EXPECT_EQ(test::execute_like_dispatcher(jit, caller_code, *m_cpu),
                  JitExecResult::Continue);
        m_cpu->materialize_lazy_flags();
        EXPECT_EQ(m_cpu->gpr.rax, 42u);
        EXPECT_EQ(m_cpu->gpr.rdx, 42u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        EXPECT_EQ(m_cpu->rip, 0x1008u);
        EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
        // Push then matching pop: the top is back where it started and the
        // popped slot still names the CALL's return RIP.
        const u64* const top = jit.shadow_ret_top_for_test();
        EXPECT_EQ(top, top0);
        const auto* slot = reinterpret_cast<const u64*>(
            reinterpret_cast<uintptr_t>(top0) + 16);
        if (clear_pop_enabled()) {
            // VITREO_JIT_SHADOW_RET_CLEAR_POP: the native RET zeroed it.
            EXPECT_EQ(slot[0], 0u);
            EXPECT_EQ(slot[1], 0u);
        } else {
            EXPECT_EQ(slot[0], 0x1005u);
            EXPECT_NE(slot[1], 0u);
        }
    }
}

// Intel SDM Vol. 2 RET: the qword at [RSP] is the target. A ring entry for a
// different RIP is a miss (no pop) and the ordinary tail reaches [RSP].
TEST_F(JitExecTest, ShadowRetGuestModifiedReturnAddressMisses) {
    SHADOW_RET_PROLOGUE();
    const u8 predicted_return[] = {0xB8, 0x11, 0x00, 0x00, 0x00};
    const u8 alternate_return[] = {0xB8, 0x22, 0x00, 0x00, 0x00};
    const u8 callee[] = {
        0x48, 0xB8, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x48, 0x89, 0x04, 0x24,  // mov [rsp],rax
        0xC3,                    // ret
    };
    const u8 caller[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};
    publish64(0x1005, predicted_return, sizeof(predicted_return));
    publish64(0x3000, alternate_return, sizeof(alternate_return));
    publish64(0x2000, callee, sizeof(callee));
    BasicBlock* source = publish64(0x1000, caller, sizeof(caller));
    CompiledBlock caller_code = compiled_from_cache(*source);
    for (int round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->rip = 0x1000;
        EXPECT_EQ(test::execute_like_dispatcher(jit, caller_code, *m_cpu),
                  JitExecResult::Continue);
        EXPECT_EQ(m_cpu->gpr.rax, 0x22u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        EXPECT_EQ(m_cpu->rip, 0x3005u);
    }
}

// longjmp / SEH-unwind shape: the inner function discards its caller's
// frame and returns straight to the outer return site. The ring top names
// the skipped frame, so the RET misses and the ordinary tail is taken; the
// skipped frame's continuation (which would set EAX to 0x99) never runs.
TEST_F(JitExecTest, ShadowRetSkippedFrameTakesTheOrdinaryTail) {
    SHADOW_RET_PROLOGUE();
    const u8 outer_return[] = {0x48, 0x89, 0xC2};  // 0x1005 mov rdx,rax
    const u8 mid_return[] = {
        0xB8, 0x99, 0x00, 0x00, 0x00,  // 0x2005 mov eax,0x99 (skipped)
        0xC3,                          // ret
    };
    const u8 mid[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};  // 0x2000 call 0x3000
    const u8 inner[] = {
        0xB8, 0x07, 0x00, 0x00, 0x00,  // mov eax,7
        0x48, 0x83, 0xC4, 0x08,        // add rsp,8 (drop mid's return)
        0xC3,                          // ret -> 0x1005
    };
    const u8 outer[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};  // 0x1000 call 0x2000
    publish64(0x1005, outer_return, sizeof(outer_return));
    publish64(0x2005, mid_return, sizeof(mid_return));
    publish64(0x3000, inner, sizeof(inner));
    publish64(0x2000, mid, sizeof(mid));
    BasicBlock* source = publish64(0x1000, outer, sizeof(outer));
    CompiledBlock outer_code = compiled_from_cache(*source);
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rdx = 0;
        m_cpu->rip = 0x1000;
        EXPECT_EQ(test::execute_like_dispatcher(jit, outer_code, *m_cpu),
                  JitExecResult::Continue);
        EXPECT_EQ(m_cpu->gpr.rax, 7u);
        EXPECT_EQ(m_cpu->gpr.rdx, 7u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        EXPECT_EQ(m_cpu->rip, 0x1008u);
    }
}

// Recursion far deeper than the 64-entry ring: pushes wrap and overwrite the
// oldest entries, and every return still reaches its architectural target.
TEST_F(JitExecTest, ShadowRetRecursionDeeperThanTheRing) {
    SHADOW_RET_PROLOGUE();
    const u8 f_head[] = {
        0xFF, 0xC9,                    // 0x2000 dec ecx
        0x74, 0x05,                    // 0x2002 jz 0x2009
        0xE8, 0xF7, 0xFF, 0xFF, 0xFF,  // 0x2004 call 0x2000
    };
    const u8 f_tail[] = {
        0x83, 0xC0, 0x01,  // 0x2009 add eax,1
        0xC3,              // 0x200C ret
    };
    const u8 continuation[] = {0x48, 0x89, 0xC2};  // 0x1005 mov rdx,rax
    publish64(0x1005, continuation, sizeof(continuation));
    publish64(0x2009, f_tail, sizeof(f_tail));
    publish64(0x2000, f_head, sizeof(f_head));
    const u8 call_f[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};
    publish64(0x1000, call_f, sizeof(call_f));

    constexpr u32 kDepth = 5 * (kShadowRetRingBytes / 16) + 3;
    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->gpr.rax = 0;
    m_cpu->gpr.rdx = 0;
    m_cpu->gpr.rcx = kDepth;
    m_cpu->rip = 0x1000;
    for (int entries = 0; entries < 256 && m_cpu->rip != 0x1008; ++entries) {
        BasicBlock* block = cache.lookup(m_cpu->rip);
        ASSERT_NE(block, nullptr) << std::hex << m_cpu->rip;
        CompiledBlock entry = compiled_from_cache(*block);
        ASSERT_EQ(test::execute_like_dispatcher(jit, entry, *m_cpu),
                  JitExecResult::Continue);
    }
    EXPECT_EQ(m_cpu->rip, 0x1008u);
    EXPECT_EQ(m_cpu->gpr.rcx, 0u);
    EXPECT_EQ(m_cpu->gpr.rax, kDepth);
    EXPECT_EQ(m_cpu->gpr.rdx, kDepth);
    EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
}

// Eviction / SMC / arena retirement / pin-layout change all reach
// invalidate_return_predictors(): it must leave no continuation in the ring.
TEST_F(JitExecTest, ShadowRetRingIsWipedWithTheReturnPredictors) {
    SHADOW_RET_PROLOGUE();
    const u8 alternate_return[] = {0xB8, 0x22, 0x00, 0x00, 0x00};
    const u8 predicted_return[] = {0xB8, 0x11, 0x00, 0x00, 0x00};
    const u8 callee[] = {
        0x48, 0xB8, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x48, 0x89, 0x04, 0x24,  // mov [rsp],rax -- the entry is not popped
        0xC3,
    };
    const u8 caller[] = {0xE8, 0xFB, 0x0F, 0x00, 0x00};
    publish64(0x1005, predicted_return, sizeof(predicted_return));
    publish64(0x3000, alternate_return, sizeof(alternate_return));
    publish64(0x2000, callee, sizeof(callee));
    BasicBlock* source = publish64(0x1000, caller, sizeof(caller));
    CompiledBlock caller_code = compiled_from_cache(*source);
    m_cpu->init_long_mode();
    m_cpu->gpr.rsp = 0x10000;
    m_cpu->rip = 0x1000;
    ASSERT_EQ(test::execute_like_dispatcher(jit, caller_code, *m_cpu),
              JitExecResult::Continue);
    ASSERT_EQ(m_cpu->rip, 0x3005u);
    EXPECT_GT(jit.shadow_ret_live_entries_for_test(), 0u);
    jit.invalidate_return_predictors_for_test();
    EXPECT_EQ(jit.shadow_ret_live_entries_for_test(), 0u);
}

// Off (=0), or without NATIVE_CALLRET: no ring code emitted.
TEST_F(JitExecTest, ShadowRetOffOrWithoutNativeCallretEmitsNoRing) {
    JitLinkGuard link_guard;
    const u8 ret_code[] = {0xC3};
    {
        EnvGuard native{"VITREO_JIT_NATIVE_CALLRET", "1"};
        EnvGuard shadow{"VITREO_JIT_SHADOW_RET", "0"};
        JitCompiler jit(*m_memory);
        BasicBlock block = build_block64_at(0x1000, ret_code, sizeof(ret_code));
        CompiledBlock* compiled = jit.compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_FALSE(contains_word(*compiled, kShadowTopLoad));
    }
    {
        EnvGuard native{"VITREO_JIT_NATIVE_CALLRET", "0"};
        EnvGuard shadow{"VITREO_JIT_SHADOW_RET", "1"};
        EnvGuard ring_form{"VITREO_JIT_SHADOW_RSPIDX", "0"};
        JitCompiler jit(*m_memory);
        BasicBlock block = build_block64_at(0x1000, ret_code, sizeof(ret_code));
        CompiledBlock* compiled = jit.compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_FALSE(contains_word(*compiled, kShadowTopLoad));
    }
}

// VITREO_JIT_SHADOW_CALL_IND: an indirect CALL whose inline-cache/L1 probe
// hits pushes the ring entry itself and BLRs into the callee's linked entry;
// the callee's RET returns natively to the continuation after the BLR.
TEST_F(JitExecTest, ShadowCallIndRoundTripReturnsNatively) {
    // Stencil CALL r/m tails; tier-1 IR ones BLR only with VITREO_JIT_IR_IND_IC.
    vitreo::cpu::jit::test::IrTier0FirstCompile stencil_tails;
    EnvGuard ind{"VITREO_JIT_SHADOW_CALL_IND", "1"};
    JitCompiler::set_ind_ic_for_test(1);
    struct IcReset {
        ~IcReset() { JitCompiler::set_ind_ic_for_test(-1); }
    } ic_reset;
    SHADOW_RET_PROLOGUE();
    const u8 continuation[] = {0x48, 0x89, 0xC2};  // 0x1007 mov rdx,rax
    const u8 callee[] = {
        0xB8, 0x2A, 0x00, 0x00, 0x00,  // mov eax,42
        0xC3,                          // ret
    };
    const u8 caller[] = {
        0xB8, 0x00, 0x20, 0x00, 0x00,  // 0x1000 mov eax,0x2000
        0xFF, 0xD0,                    // 0x1005 call rax -> returns to 0x1007
    };
    publish64(0x1007, continuation, sizeof(continuation));
    publish64(0x2000, callee, sizeof(callee));
    BasicBlock* source = publish64(0x1000, caller, sizeof(caller));
    CompiledBlock caller_code = compiled_from_cache(*source);
    EXPECT_TRUE(contains_word(caller_code, 0xD63F0200u))  // BLR X16
        << "the CALL r/m tail does not enter its callee with BLR";
    const u64* const top0 = jit.shadow_ret_top_for_test();
    for (int round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        m_cpu->init_long_mode();
        m_cpu->gpr.rsp = 0x10000;
        m_cpu->gpr.rax = 0;
        m_cpu->gpr.rdx = 0;
        m_cpu->rip = 0x1000;
        m_cpu->flags.rflags = 0x8D7u;
        EXPECT_EQ(test::execute_like_dispatcher(jit, caller_code, *m_cpu),
                  JitExecResult::Continue);
        m_cpu->materialize_lazy_flags();
        EXPECT_EQ(m_cpu->gpr.rax, 42u);
        EXPECT_EQ(m_cpu->gpr.rdx, 42u);
        EXPECT_EQ(m_cpu->gpr.rsp, 0x10000u);
        EXPECT_EQ(m_cpu->rip, 0x100Au);
        EXPECT_EQ(m_cpu->flags.rflags, 0x8D7u);
        EXPECT_EQ(m_memory->read_u64(0xFFF8).value_or(0), 0x1007u);
        EXPECT_EQ(jit.shadow_ret_top_for_test(), top0);
        const auto* slot = reinterpret_cast<const u64*>(
            reinterpret_cast<uintptr_t>(top0) + 16);
        if (clear_pop_enabled()) {
            EXPECT_EQ(slot[0], 0u);
            EXPECT_EQ(slot[1], 0u);
        } else {
            EXPECT_EQ(slot[0], 0x1007u);
            EXPECT_NE(slot[1], 0u);
        }
    }
}
