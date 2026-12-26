// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_jit_cfg_dispatch.cpp
/// @brief Control Flow Guard dispatch through the runtime's `jmp rax` stub
///        (core/cpu/jit/guard_cf_dispatch.hpp), on both JIT tiers.
///
/// `call [p]` / `jmp [p]` with [p] = the stub is architecturally
/// `push next_rip (CALL only); RIP := RAX`, except that a non-canonical RAX
/// raises #GP(0) at the stub (Intel SDM Vol. 2 CALL, JMP). The JIT may skip
/// the stub only when the loaded pointer really is the stub at run time and
/// RAX is canonical; every other case must transfer exactly where the
/// instruction says.

#if defined(__aarch64__)
#include "ir_x64_memory_fixture.hpp"
#include "core/cpu/jit/guard_cf_dispatch.hpp"
#include "core/cpu/jit/jit_compile_memo.hpp"

#include <cstring>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_memory;

namespace {

// Slot and stub share the code page: a RIP-relative disp32 reaches +/-2 GiB.
constexpr GuestAddr kSlot = kCode + 0x400;   // __guard_dispatch_icall_fptr
constexpr GuestAddr kStub = kCode + 0x600;   // FF E0: jmp rax
constexpr GuestAddr kCallee = kCode + 0x800;
constexpr GuestAddr kStackTop = kStack + 0x800;

// FF /2 and FF /4 with a RIP-relative operand naming kSlot from kCode.
std::vector<u8> rip_relative(u8 modrm, usize prefix_len = 0) {
    std::vector<u8> bytes{0xFF, modrm};
    append_disp32(bytes, static_cast<i64>(kSlot) -
                             static_cast<i64>(kCode + prefix_len + 6));
    return bytes;
}

/// Parameter: true = IR tier (tier 1 on first compile), false = stencil.
class CfgDispatch : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (GetParam() && !JitCompiler::ir_enabled_for(true))
            GTEST_SKIP() << "x64 IR explicitly disabled by policy";
        ASSERT_TRUE(memory.map_region(kCode, 0x1000,
                                      MemoryProtection::ReadWriteExecute));
        ASSERT_TRUE(memory.map_region(kStack, 0x1000,
                                      MemoryProtection::ReadWrite));
        const u8 jmp_rax[] = {0xFF, 0xE0};
        ASSERT_TRUE(memory.write_bytes(kStub, jmp_rax, sizeof(jmp_rax)));
        ASSERT_TRUE(memory.write_u64(kSlot, kStub));
        // Published before the compiler exists, as the loader does before
        // guest code runs: the compiler's context is filled on registration.
        set_guard_cf_dispatch_stub(kStub);
        jit = std::make_unique<JitCompiler>(memory);
    }
    void TearDown() override {
        jit.reset();
        set_guard_cf_dispatch_stub(0);
    }

    CompiledBlock* compile(const std::vector<u8>& bytes) {
        EXPECT_TRUE(memory.write_bytes(kCode, bytes.data(), bytes.size()));
        BasicBlock block;
        block.start_addr = kCode;
        block.is_64bit = true;
        MemoryByteReader reader(bytes.data(), bytes.size());
        while (reader.remaining()) {
            DecodedInstruction instruction;
            const auto result = decode_instruction(reader, DecodeMode::Mode64,
                                                   instruction);
            EXPECT_EQ(result, DecodeError::Success);
            if (result != DecodeError::Success) return nullptr;
            block.instructions.push_back(instruction);
        }
        block.byte_length = static_cast<u32>(bytes.size());
        block.instruction_count = static_cast<u32>(block.instructions.size());
        if (!GetParam()) {
            vitreo::cpu::jit::test::IrTier0FirstCompile tier0;
            auto* native = jit->compile(block);
            EXPECT_NE(native, nullptr);
            EXPECT_FALSE(jit->ir_emit_active()) << "expected the stencil tier";
            return native;
        }
        vitreo::cpu::jit::test::IrTier1FirstCompile tier1;
        const auto lowered = jit->ir_build_block(block);
        EXPECT_TRUE(lowered.ok) << ir::decline_reason_name(lowered.reason);
        if (!lowered.ok) return nullptr;
        auto* native = jit->compile(block);
        EXPECT_NE(native, nullptr);
        EXPECT_TRUE(jit->ir_emit_active())
            << "must execute native IR; backend declined with "
            << ir::decline_reason_name(jit->ir_emit_decline_reason());
        return native;
    }

    CpuState seed(u64 rax) {
        CpuState state;
        state.init_long_mode();
        state.rip = kCode;
        state.flags.rflags = 0xAD7;
        state.gpr.rax = rax;
        state.gpr.rsp = kStackTop;
        return state;
    }

    GuestMemory memory;
    std::unique_ptr<JitCompiler> jit;
};

TEST_P(CfgDispatch, CallThroughStubTransfersToRaxAfterThePush) {
    const auto bytes = rip_relative(0x15);  // call [rip+slot]
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(kCallee);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    ASSERT_FALSE(state.pending_raise.active);
    EXPECT_EQ(state.rip, kCallee);
    EXPECT_EQ(state.gpr.rax, kCallee);
    EXPECT_EQ(state.gpr.rsp, kStackTop - 8);
    EXPECT_EQ(memory.read_u64(kStackTop - 8).value_or(0), kCode + bytes.size());
    state.materialize_lazy_flags();
    EXPECT_EQ(state.flags.rflags, 0xAD7u);
}

TEST_P(CfgDispatch, JmpThroughStubTransfersToRaxWithoutAPush) {
    const auto bytes = rip_relative(0x25);  // jmp [rip+slot]
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(kCallee);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    ASSERT_FALSE(state.pending_raise.active);
    EXPECT_EQ(state.rip, kCallee);
    EXPECT_EQ(state.gpr.rsp, kStackTop);
    state.materialize_lazy_flags();
    EXPECT_EQ(state.flags.rflags, 0xAD7u);
}

// Intel SDM Vol. 2 JMP: a non-canonical RAX faults at the stub's `jmp rax`,
// so the call must still go to the stub (with its push done).
TEST_P(CfgDispatch, NonCanonicalRaxStillGoesToTheStub) {
    for (u64 rax : {0x0000800000000000ull, 0x7FFF000000001000ull,
                    0xFFFF7FFFFFFFFFFFull}) {
        const auto bytes = rip_relative(0x15);
        auto* native = compile(bytes);
        ASSERT_NE(native, nullptr);
        auto state = seed(rax);
        ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
        EXPECT_EQ(state.rip, kStub) << std::hex << rax;
        EXPECT_EQ(state.gpr.rsp, kStackTop - 8);
        EXPECT_EQ(memory.read_u64(kStackTop - 8).value_or(0),
                  kCode + bytes.size());
    }
}

// High canonical addresses are redirected like low ones.
TEST_P(CfgDispatch, HighCanonicalRaxIsRedirected) {
    const auto bytes = rip_relative(0x15);
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(0xFFFF800000001000ull);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, 0xFFFF800000001000ull);
}

// The compile-time view is only a hint: a guest that repoints the CFG
// function pointer after translation transfers to the new pointer.
TEST_P(CfgDispatch, RepointedSlotTransfersToTheNewPointer) {
    const auto bytes = rip_relative(0x15);
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(memory.write_u64(kSlot, kCallee + 0x40));
    auto state = seed(kCallee);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, kCallee + 0x40);
    EXPECT_EQ(state.gpr.rsp, kStackTop - 8);
}

TEST_P(CfgDispatch, NullSlotIsNeverRedirected) {
    const auto bytes = rip_relative(0x15);
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    ASSERT_TRUE(memory.write_u64(kSlot, 0));
    auto state = seed(kCallee);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, 0u);
}

// Only the RIP-relative form is how /guard:cf code reaches the pointer; a
// register-based operand that happens to hold the stub is a plain call.
TEST_P(CfgDispatch, RegisterBasedOperandIsAPlainIndirectCall) {
    const std::vector<u8> bytes{0xFF, 0x13};  // call [rbx]
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(kCallee);
    state.gpr.rbx = kSlot;
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, kStub);
}

// The guard sits between a flag-setting instruction and the transfer; the
// flags must reach the target untouched.
TEST_P(CfgDispatch, FlagsFromBeforeTheCallSurviveTheRedirect) {
    std::vector<u8> bytes{0x48, 0x39, 0xD1};  // cmp rcx,rdx
    const auto call = rip_relative(0x15, bytes.size());
    bytes.insert(bytes.end(), call.begin(), call.end());
    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(kCallee);
    state.gpr.rcx = 1;
    state.gpr.rdx = 2;
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, kCallee);
    state.materialize_lazy_flags();
    // 1 - 2: CF=1 (borrow), ZF=0, SF=1, OF=0 (Intel SDM Vol. 2 CMP).
    EXPECT_EQ(state.flags.rflags & 0x1u, 0x1u);
    EXPECT_EQ(state.flags.rflags & 0x40u, 0u);
    EXPECT_EQ(state.flags.rflags & 0x80u, 0x80u);
    EXPECT_EQ(state.flags.rflags & 0x800u, 0u);
}

// Stored and imaged translations are shared between processes, whose stub
// may sit elsewhere: the emitted words must not depend on its address. Two
// fresh compilers already differ in per-compile words (a tier counter slot,
// for one), so the reference is two compiles with the same stub: a compile
// with the stub moved may differ only where those two already do.
TEST_P(CfgDispatch, EmittedWordsDoNotDependOnTheStubAddress) {
    // Every compile must be fresh, not shared through the process memo.
    const bool memo = JitCompileMemo::s_compiled_memo_enabled.exchange(false);
    struct Restore {
        bool value;
        ~Restore() { JitCompileMemo::s_compiled_memo_enabled.store(value); }
    } restore{memo};
    const auto bytes = rip_relative(0x15);
    const auto fresh_words = [&](GuestAddr stub) {
        const u8 jmp_rax[] = {0xFF, 0xE0};
        EXPECT_TRUE(memory.write_bytes(stub, jmp_rax, sizeof(jmp_rax)));
        EXPECT_TRUE(memory.write_u64(kSlot, stub));
        jit.reset();
        set_guard_cf_dispatch_stub(stub);
        jit = std::make_unique<JitCompiler>(memory);
        auto* native = compile(bytes);
        EXPECT_NE(native, nullptr);
        std::vector<u32> words;
        if (native == nullptr) return words;
        words.resize(native->code_size / sizeof(u32));
        std::memcpy(words.data(), native->code, words.size() * sizeof(u32));
        return words;
    };
    constexpr GuestAddr other_stub = kCode + 0x700;
    const auto same_a = fresh_words(kStub);
    const auto same_b = fresh_words(kStub);
    const auto moved = fresh_words(other_stub);
    ASSERT_FALSE(same_a.empty());
    ASSERT_EQ(same_a.size(), same_b.size());
    ASSERT_EQ(same_a.size(), moved.size());
    for (usize i = 0; i < same_a.size(); ++i) {
        if (same_a[i] == same_b[i]) {
            EXPECT_EQ(same_a[i], moved[i]) << "word " << i
                << " depends on the stub address";
        }
    }

    auto* native = compile(bytes);
    ASSERT_NE(native, nullptr);
    auto state = seed(kCallee);
    ASSERT_EQ(jit->execute(*native, state), JitExecResult::Continue);
    EXPECT_EQ(state.rip, kCallee);
}

INSTANTIATE_TEST_SUITE_P(BothTiers, CfgDispatch, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? std::string("Ir")
                                               : std::string("Stencil");
                         });

}  // namespace
#endif  // __aarch64__
