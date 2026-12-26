// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT vs Interpreter parity tests -- 64-bit long mode: every instruction that
// writes part of an XMM register, followed by instructions that read a lane of
// it, read all of it, or write another part of it.
//
// The JIT keeps the register in a host one and stores it whole, and a scalar
// result keeps the destination's upper elements through FPCR.NEP, so what one
// instruction leaves above its own lane is what the next one must see. XMM15
// has no cache register and takes the other path.
// Semantics: Intel SDM Vol. 1 10.4.1 and 11.4.1 (scalar operations leave the
// upper elements unchanged) and Vol. 2, each instruction; "DPPS", "DPPD".

#include "jit_parity_64_fixture.hpp"

#include <vector>

namespace {

constexpr GuestAddr kData = 0x40000;

using Bytes = std::vector<u8>;

// Operand order: ModRM 0xC1 is xmm0, xmm1 (or a GPR in the second place).
const Bytes kWriters[] = {
    {0xF3, 0x0F, 0x10, 0xC1},              // movss xmm0, xmm1
    {0xF3, 0x0F, 0x11, 0xC8},              // movss xmm0, xmm1 (store form)
    {0xF2, 0x0F, 0x10, 0xC1},              // movsd xmm0, xmm1
    {0xF2, 0x0F, 0x11, 0xC8},              // movsd xmm0, xmm1 (store form)
    {0xF3, 0x0F, 0x10, 0xC0},              // movss xmm0, xmm0
    {0xF3, 0x0F, 0x10, 0x00},              // movss xmm0, [rax]
    {0xF2, 0x0F, 0x10, 0x00},              // movsd xmm0, [rax]
    {0x0F, 0x12, 0x00},                    // movlps xmm0, [rax]
    {0x0F, 0x16, 0x00},                    // movhps xmm0, [rax]
    {0x66, 0x0F, 0x6E, 0xC1},              // movd xmm0, ecx
    {0x66, 0x48, 0x0F, 0x6E, 0xC1},        // movq xmm0, rcx
    {0xF3, 0x0F, 0x7E, 0xC1},              // movq xmm0, xmm1
    {0x66, 0x0F, 0xD6, 0xC8},              // movq xmm0, xmm1 (store form)
    {0xF3, 0x0F, 0x2A, 0xC1},              // cvtsi2ss xmm0, ecx
    {0xF2, 0x0F, 0x2A, 0xC1},              // cvtsi2sd xmm0, ecx
    {0xF3, 0x48, 0x0F, 0x2A, 0xC1},        // cvtsi2ss xmm0, rcx
    {0xF2, 0x48, 0x0F, 0x2A, 0xC1},        // cvtsi2sd xmm0, rcx
    {0xF3, 0x0F, 0x5A, 0xC1},              // cvtss2sd xmm0, xmm1
    {0xF2, 0x0F, 0x5A, 0xC1},              // cvtsd2ss xmm0, xmm1
    {0xF3, 0x0F, 0x51, 0xC1},              // sqrtss xmm0, xmm1
    {0xF2, 0x0F, 0x51, 0xC0},              // sqrtsd xmm0, xmm0
    {0xF3, 0x0F, 0x53, 0xC1},              // rcpss xmm0, xmm1
    {0xF3, 0x0F, 0x52, 0xC1},              // rsqrtss xmm0, xmm1
    {0xF3, 0x0F, 0x58, 0xC1},              // addss xmm0, xmm1
    {0xF2, 0x0F, 0x5C, 0xC1},              // subsd xmm0, xmm1
    {0xF3, 0x0F, 0x59, 0x00},              // mulss xmm0, [rax]
    {0xF3, 0x0F, 0x5E, 0xC1},              // divss xmm0, xmm1
    {0xF3, 0x0F, 0x5D, 0xC1},              // minss xmm0, xmm1
    {0xF2, 0x0F, 0x5F, 0xC1},              // maxsd xmm0, xmm1
    {0xF3, 0x0F, 0xC2, 0xC1, 0x01},        // cmpltss xmm0, xmm1
    {0x66, 0x0F, 0xC4, 0xC1, 0x03},        // pinsrw xmm0, ecx, 3
    {0x66, 0x0F, 0x3A, 0x22, 0xC1, 0x02},  // pinsrd xmm0, ecx, 2
    {0x66, 0x0F, 0x3A, 0x21, 0xC1, 0x91},  // insertps xmm0, xmm1, 0x91
    {0x66, 0x0F, 0x3A, 0x0A, 0xC1, 0x01},  // roundss xmm0, xmm1, 1
    {0x66, 0x0F, 0x3A, 0x0D, 0xC1, 0x01},  // blendpd xmm0, xmm1, 1
    {0x0F, 0x57, 0xC0},                    // xorps xmm0, xmm0
    {0xF2, 0x0F, 0x7C, 0xC1},              // haddps xmm0, xmm1
    {0x66, 0x0F, 0xF2, 0xC1},              // pslld xmm0, xmm1
};

const Bytes kReaders[] = {
    {0xF3, 0x0F, 0x59, 0xC2},              // mulss xmm0, xmm2
    {0xF3, 0x0F, 0x58, 0xD8},              // addss xmm3, xmm0
    {0xF2, 0x0F, 0x58, 0xC2},              // addsd xmm0, xmm2
    {0x0F, 0x59, 0xC2},                    // mulps xmm0, xmm2
    {0x0F, 0x28, 0xE0},                    // movaps xmm4, xmm0
    {0x0F, 0xC6, 0xC0, 0x1B},              // shufps xmm0, xmm0, 0x1B
    {0x66, 0x0F, 0x7E, 0xC2},              // movd edx, xmm0
    {0xF3, 0x0F, 0x2C, 0xD0},              // cvttss2si edx, xmm0
    {0xF3, 0x0F, 0x10, 0xE8},              // movss xmm5, xmm0
    {0x0F, 0x11, 0x40, 0x40},              // movups [rax+0x40], xmm0
    {0x66, 0x0F, 0x3A, 0x0A, 0xF0, 0x01},  // roundss xmm6, xmm0, 1
    {0xF3, 0x0F, 0xC2, 0xC2, 0x01},        // cmpltss xmm0, xmm2
};

constexpr u32 kLanes[][4] = {
    {0x3FC00000u, 0x40100000u, 0xC0400000u, 0x3F000000u},  // ordinary
    {0x7F800001u, 0x7FF00000u, 0xFFC12345u, 0x7F800000u},  // SNaN, Inf
    {0x00000001u, 0x00000001u, 0x807FFFFFu, 0x80000000u},  // denormals, -0
};

}  // namespace

class JitParity64PartialXmmWrites : public JitParity64Test {
protected:
    void SetUp() override {
        JitParity64Test::SetUp();
        map_tracked_region(kData, 0x1000);
        const u32 words[4] = {0xC0A00000u, 0x3FF80000u, 0x7FC00055u, 0x00000002u};
        ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(words), sizeof(words)));
    }

    static void seed(CpuState& cpu, usize row) {
        for (usize r = 0; r < 16; ++r) {
            for (usize i = 0; i < 4; ++i) {
                cpu.sse.xmm[r].u32_[i] = kLanes[(row + r) % std::size(kLanes)][(i + r / 3) % 4];
            }
        }
        cpu.gpr.set64(RAX, kData);
        cpu.gpr.set64(RCX, 0xFFFFFFF9'40490FDBull);
    }

    void run(const Bytes& code, usize row) {
        // The JIT stops compiling an address after nine rewrites.
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        check_parity(code.data(), code.size(),
                     [row](CpuState& cpu) { seed(cpu, row); }, false, true, true);
    }
};

TEST_F(JitParity64PartialXmmWrites, EveryReaderAfterEveryWriter) {
    for (usize row = 0; row < std::size(kLanes); ++row) {
        for (usize w = 0; w < std::size(kWriters); ++w) {
            Bytes code;
            for (const Bytes& reader : kReaders) {
                code.insert(code.end(), kWriters[w].begin(), kWriters[w].end());
                code.insert(code.end(), reader.begin(), reader.end());
            }
            run(code, row);
            if (HasFailure()) FAIL() << "writer " << w << " row " << row;
        }
    }
}

TEST_F(JitParity64PartialXmmWrites, Xmm15HasNoCacheRegister) {
    const Bytes code = {
        0xF3, 0x44, 0x0F, 0x2A, 0xF9,        // cvtsi2ss xmm15, ecx
        0xF3, 0x44, 0x0F, 0x58, 0xF9,        // addss xmm15, xmm1
        0xF3, 0x45, 0x0F, 0x51, 0xFF,        // sqrtss xmm15, xmm15
        0xF3, 0x44, 0x0F, 0x5A, 0xF9,        // cvtss2sd xmm15, xmm1
        0xF2, 0x41, 0x0F, 0x58, 0xC7,        // addsd xmm0, xmm15
        0xF3, 0x41, 0x0F, 0x10, 0xD7,        // movss xmm2, xmm15
        0x41, 0x0F, 0x28, 0xE7,              // movaps xmm4, xmm15
    };
    for (usize row = 0; row < std::size(kLanes); ++row) run(code, row);
}

TEST_F(JitParity64PartialXmmWrites, DotProductsTakeEveryImmediate) {
    for (const u8 op : {u8{0x40}, u8{0x41}}) {
        for (usize row = 0; row < std::size(kLanes); ++row) {
            for (int imm = 0; imm < 256; imm += 32) {
                Bytes code;
                for (int i = imm; i < imm + 32; ++i) {
                    const auto b = static_cast<u8>(i);
                    // reload, op xmm0, xmm1; op xmm3, xmm3; op xmm4, [rax]
                    for (const Bytes& one : {Bytes{0x0F, 0x28, 0xC5},
                                             Bytes{0x66, 0x0F, 0x3A, op, 0xC1, b},
                                             Bytes{0x66, 0x0F, 0x3A, op, 0xDB, b},
                                             Bytes{0x66, 0x0F, 0x3A, op, 0x20, b}}) {
                        code.insert(code.end(), one.begin(), one.end());
                    }
                }
                run(code, row);
                if (HasFailure()) FAIL() << "op " << int(op) << " imm " << imm << " row " << row;
            }
        }
    }
}
