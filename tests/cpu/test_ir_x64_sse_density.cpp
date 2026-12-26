// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_sse_density.cpp
/// @brief ARM words per x86 instruction of typical x64 float blocks, on the
///        stencil tier and on the IR.
///
/// The shapes are the ones float-heavy code repeats: a matrix times a vector,
/// a scalar dot product with a compare, a mask select, an integer-float round
/// trip, a bit-flag walk. VITREO_TEST_PRINT_WORDS=1 also prints each block's
/// IR words, to be disassembled.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

#include <cstdlib>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

constexpr std::vector<int> op(int code) { return {0x0F, code}; }

class IrX64SseDensity : public IrX64SseTest {
protected:
    struct Words { double ir{0}, stencil{0}; };

    Words measure(const char* name, const Asm& code) {
        CompiledBlock* block = prepare(code.bytes);
        if (block == nullptr) {
            ADD_FAILURE() << name;
            return {};
        }
        CpuState s = start_state();
        for (usize at = 0; at < kDataWindow; at += 16)
            put(at, singles(0x3F800000, 0x40000000, 0x3F000000, 0xC0400000));
        for (int x = 0; x < 16; ++x) set(s, x, singles(0x3F800000, 0x40490FDB, 0xBF800000, 0x3E800000));
        s.gpr.set64(1, kData + 0x40);
        s.gpr.set64(2, kData + 0x80);
        EXPECT_TRUE(matches(*block, s, [&] { return std::string(name); }));

        const usize count = instructions(code.bytes);
        Words w;
        w.ir = static_cast<double>(hot_words(*block)) / static_cast<double>(count);
        if (std::getenv("VITREO_TEST_PRINT_WORDS")) {
            std::printf("%s:\n", name);
            const auto* words = static_cast<const u32*>(block->code);
            for (usize i = 0; i < hot_words(*block); ++i)
                std::printf("0x%02x 0x%02x 0x%02x 0x%02x\n", words[i] & 0xFF,
                            (words[i] >> 8) & 0xFF, (words[i] >> 16) & 0xFF, words[i] >> 24);
        }
        {
            vitreo::cpu::jit::test::IrTier0FirstCompile tier0;
            JitCompiler stencils(memory);
            const CompiledBlock* native = stencils.compile(decode(code.bytes));
            EXPECT_NE(native, nullptr);
            EXPECT_FALSE(stencils.ir_emit_active());
            if (native != nullptr)
                w.stencil = static_cast<double>(native->code_size / sizeof(u32)) /
                            static_cast<double>(count);
        }
        JitCompiler::set_ir_tier_threshold_for_test(0);
        std::printf("%-28s %2zu instructions: stencils %5.1f words each, IR %5.1f\n", name, count,
                    w.stencil, w.ir);
        return w;
    }

private:
    static BasicBlock decode(const std::vector<u8>& bytes) {
        BasicBlock block;
        block.start_addr = kCode;
        block.is_64bit = true;
        MemoryByteReader reader(bytes.data(), bytes.size());
        while (reader.remaining()) {
            DecodedInstruction instruction;
            if (decode_instruction(reader, DecodeMode::Mode64, instruction) != DecodeError::Success)
                break;
            block.instructions.push_back(instruction);
        }
        block.byte_length = static_cast<u32>(bytes.size());
        block.instruction_count = static_cast<u32>(block.instructions.size());
        return block;
    }
    static usize instructions(const std::vector<u8>& bytes) {
        return decode(bytes).instructions.size();
    }
};

TEST_F(IrX64SseDensity, MatrixTimesVector) {
    Asm a;
    a.mem(0, op(0x28), 0, 1, 0);                      // movaps xmm0, [rcx]
    for (int column = 0; column < 4; ++column) {
        const int x = column + 1;
        a.rr(0, op(0x28), x, 0);                      // movaps xmmN, xmm0
        a.rr(0, op(0xC6), x, x, column * 0x55);       // shufps xmmN, xmmN, splat
        a.mem(0, op(0x59), x, 2, column * 16);        // mulps xmmN, [rdx+16*column]
        if (column != 0) a.rr(0, op(0x58), 1, x);     // addps xmm1, xmmN
    }
    a.mem(0, op(0x29), 1, 0, 0x30);                   // movaps [rax+30], xmm1
    const Words w = measure("matrix * vector", a);
    EXPECT_LT(w.ir, w.stencil);
}

TEST_F(IrX64SseDensity, ScalarDotAndCompare) {
    Asm a;
    a.mem(0xF3, op(0x10), 0, 1, 0).mem(0xF3, op(0x59), 0, 2, 0);
    a.mem(0xF3, op(0x10), 1, 1, 4).mem(0xF3, op(0x59), 1, 2, 4);
    a.rr(0xF3, op(0x58), 0, 1);
    a.mem(0xF3, op(0x10), 2, 1, 8).mem(0xF3, op(0x59), 2, 2, 8);
    a.rr(0xF3, op(0x58), 0, 2);
    a.mem(0, op(0x2F), 0, 1, 12);                     // comiss xmm0, [rcx+12]
    a.raw({0x0F, 0x86});                              // jbe
    append_disp32(a.bytes, 0x400);
    const Words w = measure("scalar dot, comiss, jbe", a);
    EXPECT_LT(w.ir, w.stencil);
}

TEST_F(IrX64SseDensity, CompareAndSelect) {
    Asm a;
    a.mem(0, op(0x28), 0, 1, 0);                      // movaps xmm0, [rcx]
    a.rr(0, op(0x28), 2, 0);
    a.rr(0, op(0xC2), 2, 3, 1);                       // cmpltps xmm2, xmm3
    a.rr(0, op(0x54), 0, 2);                          // andps xmm0, xmm2
    a.rr(0, op(0x55), 2, 4);                          // andnps xmm2, xmm4
    a.rr(0, op(0x56), 0, 2);                          // orps xmm0, xmm2
    a.rr(0, op(0x5D), 0, 5).rr(0, op(0x5F), 0, 6);    // minps, maxps
    a.rr(0, op(0x50), 7, 2);                          // movmskps edi, xmm2
    a.mem(0, op(0x29), 0, 0, 0x30);
    a.rr(0, {0x85}, 7, 7);                            // test edi, edi
    a.raw({0x0F, 0x84});
    append_disp32(a.bytes, 0x400);
    const Words w = measure("compare, select, clamp", a);
    EXPECT_LT(w.ir, w.stencil);
}

TEST_F(IrX64SseDensity, IntegerFloatRoundTrip) {
    Asm a;
    a.mem(0x66, op(0x6F), 0, 1, 0);                   // movdqa xmm0, [rcx]
    a.rr(0, op(0x5B), 0, 0);                          // cvtdq2ps xmm0, xmm0
    a.rr(0, op(0x59), 0, 5);                          // mulps xmm0, xmm5
    a.rr(0, op(0x58), 0, 6);                          // addps xmm0, xmm6
    a.rr(0xF3, op(0x5B), 1, 0);                       // cvttps2dq xmm1, xmm0
    a.rr(0x66, op(0x70), 2, 1, 0xEE);                 // pshufd xmm2, xmm1, 0xEE
    a.rr(0x66, op(0x7E), 1, 7);                       // movd edi, xmm1
    a.rr(0xF3, op(0x2A), 3, 7);                       // cvtsi2ss xmm3, edi
    a.rr(0xF3, op(0x5E), 3, 5);                       // divss xmm3, xmm5
    a.rr(0xF3, op(0x2C), 6, 3);                       // cvttss2si esi, xmm3
    a.mem(0x66, op(0x7F), 2, 0, 0x30);                // movdqa [rax+30], xmm2
    const Words w = measure("int <-> float", a);
    EXPECT_LT(w.ir, w.stencil);
}

TEST_F(IrX64SseDensity, BitFlags) {
    Asm a;
    a.mem(0, {0x8B}, 7, 1, 0);                        // mov edi, [rcx]
    a.rr(0, op(0xBC), 6, 7);                          // bsf esi, edi
    a.rr(0, {0x8B}, 1, 6);                            // mov ecx, esi
    a.rr(0, op(0xB3), 1, 7);                          // btr edi, ecx
    a.rr(0, {0xD3}, 4, 6);                            // shl esi, cl
    a.rr(0, op(0xBA), 4, 7, 5);                       // bt edi, 5
    a.raw({0x0F, 0x82});                              // jb
    append_disp32(a.bytes, 0x400);
    const Words w = measure("bit flags", a);
    EXPECT_LT(w.ir, w.stencil);
}

}  // namespace
#endif
