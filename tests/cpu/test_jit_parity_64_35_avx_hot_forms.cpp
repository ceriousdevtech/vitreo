// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT vs Interpreter parity tests -- 64-bit long mode: VEX forms an AVX2 x64
// guest runs in hot loops (VPSHUFB, VCVTDQ2PD, VCMPSD/VCMPSS, VPMOVMSKB).
//
// Without a lowering each form here is delegated to the interpreter one
// instruction at a time (hundreds of thousands of round trips per run of a
// browser engine's renderer).
// check_native_parity requires the JIT to lower the block with delegation
// off, and compares XMM, both YMM halves and MXCSR against the interpreter.
// Semantics: Intel SDM Vol. 2, "PSHUFB", "CVTDQ2PD", "CMPSD", "CMPSS",
// "PMOVMSKB" (VEX forms: three-operand, VEX.128 zeroes YMM[255:128]).

#include "jit_parity_64_fixture.hpp"

#include <cstring>
#include <limits>
#include <vector>

namespace {

constexpr GuestAddr kData = 0x40000;

void seed_bytes(CpuState& cpu) {
    for (int r = 0; r < 16; ++r) {
        for (int b = 0; b < 16; ++b) {
            cpu.sse.xmm[r].u8_[b] = static_cast<u8>(r * 0x13 + b * 7 + 1);
            cpu.avx.ymm_high[r].u8_[b] = static_cast<u8>(0xC0 + r * 3 + b);
        }
    }
    cpu.gpr.set64(RAX, kData);
}

void seed_doubles(CpuState& cpu, double lo0, double lo3) {
    seed_bytes(cpu);
    std::memcpy(&cpu.sse.xmm[0].u64_[0], &lo0, 8);
    std::memcpy(&cpu.sse.xmm[2].u64_[0], &lo3, 8);
}

void seed_floats(CpuState& cpu, float lo0, float lo2) {
    seed_bytes(cpu);
    std::memcpy(&cpu.sse.xmm[0].u32_[0], &lo0, 4);
    std::memcpy(&cpu.sse.xmm[2].u32_[0], &lo2, 4);
}

}  // namespace

class JitParity64AvxHotForms : public JitParity64Test {
protected:
    void SetUp() override {
        JitParity64Test::SetUp();
        map_tracked_region(kData, 0x1000);
    }
    // 32 mask bytes at kData: indices, out-of-range low nibbles and bit-7
    // zeroing bytes in both 16-byte lanes.
    void write_shuffle_mask() {
        u8 mask[32];
        for (int i = 0; i < 32; ++i) {
            mask[i] = static_cast<u8>((i * 5 + 3) & 0x0F);
            if (i % 7 == 3) mask[i] |= 0x80;
            if (i % 5 == 1) mask[i] |= 0x70;  // bits 6:4 are ignored
        }
        ASSERT_TRUE(m_memory->write_bytes(kData, mask, sizeof(mask)));
    }
    void write_i32x4(i32 a, i32 b, i32 c, i32 d) {
        const i32 v[4] = {a, b, c, d};
        ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(v), sizeof(v)));
    }
    void write_f64(double v) {
        ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(&v), sizeof(v)));
    }
    void write_f32(float v) {
        ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(&v), sizeof(v)));
    }
};

// ---------------------------------------------------------------------------
// VPSHUFB: VEX.128/256.66.0F38.WIG 00 /r. Per 128-bit lane, bit 7 of a mask
// byte zeros the result byte, bits 3:0 select from that lane of the first
// source. No alignment requirement on the memory operand.
// ---------------------------------------------------------------------------
TEST_F(JitParity64AvxHotForms, Vpshufb256MemoryMask) {
    write_shuffle_mask();
    // vpshufb ymm2, ymm1, [rax]
    check_native_parity({0xC4, 0xE2, 0x75, 0x00, 0x10}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb256MemoryMaskRipRelative) {
    // vpshufb ymm2, ymm1, [rip+0x100]: the mask is read from code memory.
    check_native_parity({0xC4, 0xE2, 0x75, 0x00, 0x15, 0x00, 0x01, 0x00, 0x00},
                        seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb256MemoryDestinationIsDataSource) {
    write_shuffle_mask();
    // vpshufb ymm1, ymm1, [rax]: destination aliases the data source.
    check_native_parity({0xC4, 0xE2, 0x75, 0x00, 0x08}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb256HighRegistersMemoryMask) {
    write_shuffle_mask();
    // vpshufb ymm12, ymm9, [rax]  (VEX.R=0 selects ymm12; vvvv=~9)
    check_native_parity({0xC4, 0x62, 0x35, 0x00, 0x20}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb256Register) {
    // vpshufb ymm2, ymm1, ymm3
    check_native_parity({0xC4, 0xE2, 0x75, 0x00, 0xD3}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb128MemoryMaskZeroesUpperLane) {
    write_shuffle_mask();
    // vpshufb xmm2, xmm1, [rax]
    check_native_parity({0xC4, 0xE2, 0x71, 0x00, 0x10}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vpshufb128RegisterZeroesUpperLane) {
    // vpshufb xmm2, xmm1, xmm3
    check_native_parity({0xC4, 0xE2, 0x71, 0x00, 0xD3}, seed_bytes, false, true);
}

// ---------------------------------------------------------------------------
// VCVTDQ2PD: VEX.128.F3.0F.WIG E6 /r (xmm1, xmm2/m64) and VEX.256 (ymm1,
// xmm2/m128). vvvv must be 1111b. Exact: every int32 is a double, no MXCSR
// effect.
// ---------------------------------------------------------------------------
TEST_F(JitParity64AvxHotForms, Vcvtdq2pd128SameRegister) {
    // vcvtdq2pd xmm1, xmm1 (the hot form)
    check_native_parity({0xC5, 0xFA, 0xE6, 0xC9}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vcvtdq2pd128Register) {
    // vcvtdq2pd xmm3, xmm2
    check_native_parity({0xC5, 0xFA, 0xE6, 0xDA}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vcvtdq2pd128Memory) {
    write_i32x4(-2147483647 - 1, 2147483647, -5, 7);
    // vcvtdq2pd xmm1, qword [rax]
    check_native_parity({0xC5, 0xFA, 0xE6, 0x08}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vcvtdq2pd256Register) {
    // vcvtdq2pd ymm1, xmm2
    check_native_parity({0xC5, 0xFE, 0xE6, 0xCA}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vcvtdq2pd256SameRegister) {
    // vcvtdq2pd ymm1, xmm1: all four sources read before the destination.
    check_native_parity({0xC5, 0xFE, 0xE6, 0xC9}, seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, Vcvtdq2pd256Memory) {
    write_i32x4(-2147483647 - 1, 2147483647, -5, 7);
    // vcvtdq2pd ymm1, oword [rax]
    check_native_parity({0xC5, 0xFE, 0xE6, 0x08}, seed_bytes, false, true);
}

// ---------------------------------------------------------------------------
// VCMPSD / VCMPSS: VEX.LIG.F2/F3.0F.WIG C2 /r ib. dst[63:0] (or [31:0]) =
// predicate(src1, src2) ? all ones : 0; the rest of dst[127:64] ([127:32])
// comes from src1 (vvvv), YMM[255:128] is zeroed. imm8[4:0] selects one of
// 32 predicates; signaling predicates set MXCSR.IE on any NaN, quiet ones
// only on an SNaN.
// ---------------------------------------------------------------------------
namespace {
const double kQNaN = std::numeric_limits<double>::quiet_NaN();
const double kSNaN = std::numeric_limits<double>::signaling_NaN();
const float kQNaNf = std::numeric_limits<float>::quiet_NaN();
const float kSNaNf = std::numeric_limits<float>::signaling_NaN();

// A double-to-float conversion quiets an SNaN; keep the NaN kind instead.
float to_f32(double v) {
    if (v == v) return static_cast<float>(v);
    u64 bits;
    std::memcpy(&bits, &v, 8);
    return (bits & (u64{1} << 51)) != 0 ? kQNaNf : kSNaNf;
}
}  // namespace

// One fixture per case: each case rewrites the code at 0x1000, and a fixture
// that does it more than the SMC limit routes the block to the interpreter.
struct CmpCase {
    bool is_double;
    bool memory;
    u8 pred;
    double a;
    double b;
};

class JitParity64AvxCmp : public JitParity64AvxHotForms,
                          public ::testing::WithParamInterface<CmpCase> {};

TEST_P(JitParity64AvxCmp, MatchesInterpreter) {
    const CmpCase c = GetParam();
    const double a = c.a, b = c.b;
    if (c.is_double) {
        if (c.memory) write_f64(b);
        // vcmpsd xmm3, xmm0, qword [rax] / xmm2, pred
        check_native_parity({0xC5, 0xFB, 0xC2, static_cast<u8>(c.memory ? 0x18 : 0xDA), c.pred},
                            [a, b](CpuState& cpu) { seed_doubles(cpu, a, b); },
                            false, true);
    } else {
        if (c.memory) write_f32(to_f32(b));
        // vcmpss xmm3, xmm0, dword [rax] / xmm2, pred
        check_native_parity({0xC5, 0xFA, 0xC2, static_cast<u8>(c.memory ? 0x18 : 0xDA), c.pred},
                            [a, b](CpuState& cpu) {
                                seed_floats(cpu, to_f32(a), to_f32(b));
                            },
                            false, true);
    }
}

std::vector<CmpCase> cmp_cases() {
    const double pairs[][2] = {{1.5, 2.5}, {2.5, 1.5}, {3.0, 3.0},
                               {kQNaN, 1.0}, {1.0, kSNaN}, {-0.0, 0.0}};
    std::vector<CmpCase> out;
    for (int d = 0; d < 2; ++d)
        for (int m = 0; m < 2; ++m)
            for (u8 pred = 0; pred < 32; ++pred)
                for (const auto& p : pairs)
                    out.push_back({d == 1, m == 1, pred, p[0], p[1]});
    return out;
}

TEST_F(JitParity64AvxHotForms, VcmpsdRipRelativeMemory) {
    // vcmpsd xmm3, xmm0, qword [rip+0x100], 5 -- the hot site's form: the
    // operand is code-relative and the immediate follows the displacement.
    check_native_parity({0xC5, 0xFB, 0xC2, 0x1D, 0x00, 0x01, 0x00, 0x00, 0x05},
                        [](CpuState& cpu) { seed_doubles(cpu, 1.0, 0); },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, VcmpssRipRelativeMemory) {
    // vcmpss xmm3, xmm0, dword [rip+0x100], 1
    check_native_parity({0xC5, 0xFA, 0xC2, 0x1D, 0x00, 0x01, 0x00, 0x00, 0x01},
                        [](CpuState& cpu) { seed_floats(cpu, 1.0f, 0); },
                        false, true);
}

INSTANTIATE_TEST_SUITE_P(EveryPredicate, JitParity64AvxCmp,
                         ::testing::ValuesIn(cmp_cases()));

// ---------------------------------------------------------------------------
// VPMOVMSKB: VEX.128/256.66.0F.WIG D7 /r. r32 gets one bit per source byte
// MSB (16 or 32 bits); the upper bits of r64 are zeroed.
// ---------------------------------------------------------------------------
TEST_F(JitParity64AvxHotForms, Vpmovmskb256) {
    // vpmovmskb eax, ymm1 (the hot form)
    check_native_parity({0xC5, 0xFD, 0xD7, 0xC1},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(RAX, 0xFFFFFFFFFFFFFFFFull);
                        },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, Vpmovmskb256HighRegisters) {
    // vpmovmskb r10d, ymm13
    check_native_parity({0xC4, 0x41, 0x7D, 0xD7, 0xD5},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(R10, 0xFFFFFFFFFFFFFFFFull);
                        },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, Vpmovmskb128) {
    // vpmovmskb eax, xmm1
    check_native_parity({0xC5, 0xF9, 0xD7, 0xC1},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(RAX, 0xFFFFFFFFFFFFFFFFull);
                        },
                        false, true);
}

// ---------------------------------------------------------------------------
// Legacy CMPSD/CMPSS m64/m32 in long mode: the same lowering, which used to
// decline every memory source in a 64-bit block. imm8[2:0] only (legacy).
// ---------------------------------------------------------------------------
TEST_F(JitParity64AvxHotForms, LegacyCmpsdMemory) {
    write_f64(2.5);
    // cmpsd xmm3, qword [rax], 1  (LT)
    check_native_parity({0xF2, 0x0F, 0xC2, 0x18, 0x01},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            const double v = 1.5;
                            std::memcpy(&cpu.sse.xmm[3].u64_[0], &v, 8);
                        },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, LegacyCmpssRipRelative) {
    // cmpss xmm3, dword [rip+0x100], 4  (NEQ)
    check_native_parity({0xF3, 0x0F, 0xC2, 0x1D, 0x00, 0x01, 0x00, 0x00, 0x04},
                        seed_bytes, false, true);
}

// ---------------------------------------------------------------------------
// PEXTRQ / VPEXTRQ r/m64, xmm, imm8: 66 REX.W 0F 3A 16 /r ib and
// VEX.128.66.0F3A.W1 16 /r ib. DEST := SRC[imm8[0]*64 +: 64]; an m64
// destination has no alignment requirement (Intel SDM Vol. 2, PEXTRQ).
// check_native_parity diffs the tracked data page, so the store is checked.
// ---------------------------------------------------------------------------

TEST_F(JitParity64AvxHotForms, VpextrqBaseIndexMemory) {
    // vpextrq qword [rbx+rax], xmm0, 1 -- the hot site's form
    check_native_parity({0xC4, 0xE3, 0xF9, 0x16, 0x04, 0x03, 0x01},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(RBX, 8);
                        },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, VpextrqLowLaneMemory) {
    // vpextrq qword [rax], xmm1, 0
    check_native_parity({0xC4, 0xE3, 0xF9, 0x16, 0x08, 0x00},
                        seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, VpextrqUnalignedMemory) {
    // vpextrq qword [rax+3], xmm4, 1
    check_native_parity({0xC4, 0xE3, 0xF9, 0x16, 0x60, 0x03, 0x01},
                        seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, VpextrqHighRegistersMemory) {
    // vpextrq qword [r9+8], xmm13, 1
    check_native_parity({0xC4, 0x43, 0xF9, 0x16, 0x69, 0x08, 0x01},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(R9, kData);
                        },
                        false, true);
}

TEST_F(JitParity64AvxHotForms, VpextrqRegister) {
    // vpextrq rcx, xmm2, 1
    check_native_parity({0xC4, 0xE3, 0xF9, 0x16, 0xD1, 0x01},
                        seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, LegacyPextrqMemory) {
    // pextrq qword [rax+16], xmm3, 0
    check_native_parity({0x66, 0x48, 0x0F, 0x3A, 0x16, 0x58, 0x10, 0x00},
                        seed_bytes, false, true);
}

TEST_F(JitParity64AvxHotForms, LegacyPextrqHighRegistersMemory) {
    // pextrq qword [r9+24], xmm12, 1
    check_native_parity({0x66, 0x4D, 0x0F, 0x3A, 0x16, 0x61, 0x18, 0x01},
                        [](CpuState& cpu) {
                            seed_bytes(cpu);
                            cpu.gpr.set64(R9, kData);
                        },
                        false, true);
}
