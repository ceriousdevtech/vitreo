// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_sse_sd.cpp
/// @brief VITREO_JIT_IR_SSE_SD: long-mode tier-1 IR scalar-double forms
///        (MOVSD x3, ADDSD/SUBSD/MULSD, CVTSI2SD) against the interpreter.

#if defined(__aarch64__)
#include "ir_x64_memory_fixture.hpp"
#include "core/math/host_fenv.hpp"

#include <cstdlib>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_memory;

namespace {

struct EnvFlag {
    explicit EnvFlag(const char* v) { setenv("VITREO_JIT_IR_SSE_SD", v, 1); }
    ~EnvFlag() { unsetenv("VITREO_JIT_IR_SSE_SD"); }
};

// Operand values: ordinary, signed zeros, infinities, quiet and signalling
// NaNs (both signs), denormals, extremes. Every pair is run, so NaN
// selection (destination first) and Inf-Inf / 0*Inf (the sign-set
// indefinite) are both covered.
const u64 kValues[] = {
    0x3FF0000000000000ull, 0xC00921FB54442D18ull, 0x0000000000000000ull,
    0x8000000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
    0x7FF8000000000001ull, 0xFFF8000000000002ull, 0x7FF0000000000003ull,
    0xFFF4000000000004ull, 0x0000000000000001ull, 0x800FFFFFFFFFFFFFull,
    0x7FEFFFFFFFFFFFFFull, 0x3CB0000000000000ull,
};

class IrX64SseSd : public IrEmit64Memory {
protected:
    void run_case(const std::vector<u8>& body, u64 a, u64 b, u64 gpr_src,
                  const char* what) {
        SCOPED_TRACE(what);
        auto oracle = seed();
        oracle.gpr.set64(0, kData);           // RAX: memory base
        oracle.gpr.set64(1, gpr_src);         // RCX: CVTSI2SD source
        for (u8 x = 0; x < 16; ++x) {
            oracle.sse.xmm[x].u64_[0] = 0x1111111111111111ull * (x + 1);
            oracle.sse.xmm[x].u64_[1] = 0xA5A5A5A500000000ull | x;
        }
        oracle.sse.xmm[3].u64_[0] = a;
        oracle.sse.xmm[5].u64_[0] = b;
        for (u64 off = 0; off < 0x40; off += 8)
            ASSERT_TRUE(memory.write_u64(kData + off, b ^ (off << 40)).is_ok());
        ASSERT_TRUE(memory.write_u64(kData + 8, b).is_ok());
        auto state = oracle;
        // The interpreter runs this form's bytes, not the previous form's
        // (compile() below only writes them after the oracle step).
        ASSERT_TRUE(memory.write_bytes(kCode, body.data(), body.size()));
        Interpreter interpreter(oracle, memory);
        const auto ref = interpreter.step();
        std::vector<u64> ref_mem;
        for (u64 off = 0; off < 0x40; off += 8)
            ref_mem.push_back(memory.read_u64(kData + off).value_or(0));
        for (u64 off = 0; off < 0x40; off += 8)
            ASSERT_TRUE(memory.write_u64(kData + off, b ^ (off << 40)).is_ok());
        ASSERT_TRUE(memory.write_u64(kData + 8, b).is_ok());
        jit = std::make_unique<JitCompiler>(memory);
        auto* native = compile(body);
        ASSERT_NE(native, nullptr);
        (void)jit->execute(*native, state);
        EXPECT_EQ(state.pending_raise.active, ref != ExecResult::Continue);
        for (u8 x = 0; x < 16; ++x) {
            EXPECT_EQ(state.sse.xmm[x].u64_[0], oracle.sse.xmm[x].u64_[0])
                << "xmm" << unsigned(x) << " low, a=" << std::hex << a << " b=" << b;
            EXPECT_EQ(state.sse.xmm[x].u64_[1], oracle.sse.xmm[x].u64_[1])
                << "xmm" << unsigned(x) << " high";
        }
        for (usize i = 0; i < ref_mem.size(); ++i)
            EXPECT_EQ(memory.read_u64(kData + i * 8).value_or(1), ref_mem[i])
                << "mem+" << i * 8;
        for (u8 r = 0; r < 16; ++r)
            EXPECT_EQ(state.gpr.get64(r), oracle.gpr.get64(r)) << "gpr" << unsigned(r);
    }
};

TEST_F(IrX64SseSd, ScalarDoubleFormsMatchTheInterpreter) {
    if (!math::sse_alternate_nan_handling())
        GTEST_SKIP() << "FADD/FSUB/FMUL forms need FPCR.AH (FEAT_AFP)";
    EnvFlag on("1");
    ASSERT_TRUE(memory.map_region(kData, 0x1000, MemoryProtection::ReadWrite));
    struct Form { std::vector<u8> body; const char* name; };
    const std::vector<Form> forms = {
        {{0xF2, 0x0F, 0x10, 0xDD}, "movsd xmm3,xmm5"},
        {{0xF2, 0x0F, 0x11, 0xEB}, "movsd xmm3,xmm5 (0F 11)"},
        {{0xF2, 0x0F, 0x10, 0x58, 0x08}, "movsd xmm3,[rax+8]"},
        {{0xF2, 0x0F, 0x11, 0x58, 0x10}, "movsd [rax+16],xmm3"},
        {{0xF2, 0x0F, 0x58, 0xDD}, "addsd xmm3,xmm5"},
        {{0xF2, 0x0F, 0x5C, 0xDD}, "subsd xmm3,xmm5"},
        {{0xF2, 0x0F, 0x59, 0xDD}, "mulsd xmm3,xmm5"},
        {{0xF2, 0x0F, 0x58, 0x58, 0x08}, "addsd xmm3,[rax+8]"},
        {{0xF2, 0x0F, 0x5C, 0x58, 0x08}, "subsd xmm3,[rax+8]"},
        {{0xF2, 0x0F, 0x59, 0x58, 0x08}, "mulsd xmm3,[rax+8]"},
        {{0xF2, 0x0F, 0x59, 0xDB}, "mulsd xmm3,xmm3"},
    };
    for (const Form& f : forms)
        for (u64 a : kValues)
            for (u64 b : kValues) run_case(f.body, a, b, 0, f.name);
    const u64 ints[] = {0, 1, 0xFFFFFFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull,
                        0x8000000000000000ull, 0x0000000080000001ull,
                        0x123456789ABCDEF1ull, 0x00000000FFFFFFFFull};
    const std::vector<Form> cvts = {
        {{0xF2, 0x48, 0x0F, 0x2A, 0xD9}, "cvtsi2sd xmm3,rcx"},
        {{0xF2, 0x0F, 0x2A, 0xD9}, "cvtsi2sd xmm3,ecx"},
        {{0xF2, 0x48, 0x0F, 0x2A, 0x58, 0x08}, "cvtsi2sd xmm3,qword [rax+8]"},
        {{0xF2, 0x0F, 0x2A, 0x58, 0x08}, "cvtsi2sd xmm3,dword [rax+8]"},
    };
    for (const Form& f : cvts)
        for (u64 n : ints) run_case(f.body, 0x3FF0000000000000ull, n, n, f.name);
}

// A faulting memory operand leaves every register and the destination as they
// were (RAX points at an unmapped page).
TEST_F(IrX64SseSd, FaultingMemoryFormsLeaveStateUntouched) {
    if (!math::sse_alternate_nan_handling())
        GTEST_SKIP() << "FADD/FSUB/FMUL forms need FPCR.AH (FEAT_AFP)";
    EnvFlag on("1");
    const std::vector<std::vector<u8>> bodies = {
        {0xF2, 0x0F, 0x10, 0x58, 0x08}, {0xF2, 0x0F, 0x11, 0x58, 0x10},
        {0xF2, 0x0F, 0x59, 0x58, 0x08}, {0xF2, 0x48, 0x0F, 0x2A, 0x58, 0x08},
    };
    for (const auto& body : bodies) {
        auto oracle = seed();
        oracle.gpr.set64(0, kData);  // not mapped in this test
        for (u8 x = 0; x < 16; ++x) oracle.sse.xmm[x].u64_[0] = 0x5555 + x;
        auto state = oracle;
        jit = std::make_unique<JitCompiler>(memory);
        auto* native = compile(body);
        ASSERT_NE(native, nullptr);
        (void)jit->execute(*native, state);
        EXPECT_TRUE(state.pending_raise.active);
        EXPECT_EQ(state.rip, kCode);
        for (u8 x = 0; x < 16; ++x)
            EXPECT_EQ(state.sse.xmm[x].u64_[0], oracle.sse.xmm[x].u64_[0]);
    }
}

// Default on; =0 restores the decline.
TEST_F(IrX64SseSd, ZeroDeclines) {
    EnvFlag off("0");
    const std::vector<u8> body = {0xF2, 0x0F, 0x59, 0xDD};
    ASSERT_TRUE(memory.write_bytes(kCode, body.data(), body.size()));
    BasicBlock block;
    block.start_addr = kCode;
    block.is_64bit = true;
    MemoryByteReader reader(body.data(), body.size());
    DecodedInstruction insn;
    ASSERT_EQ(decode_instruction(reader, DecodeMode::Mode64, insn), DecodeError::Success);
    block.instructions.push_back(insn);
    block.byte_length = static_cast<u32>(body.size());
    block.instruction_count = 1;
    EXPECT_FALSE(jit->ir_build_block(block).ok);
}

}  // namespace
#endif
