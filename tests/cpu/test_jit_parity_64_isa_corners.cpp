// SPDX-License-Identifier: LGPL-2.1-only
// Instruction corners measured on Intel silicon by
// tools/oracle_probe/isa_corner_probe.c, replayed through both engines, and
// the FP environment of the FMA3 lowerings.
#include "jit_parity_64_fixture.hpp"
#include "core/math/host_fenv.hpp"

#include <fstream>
#include <sstream>

namespace {

/// A thread whose FP environment was last used by host code: the state any
/// block may be entered in.
void enter_with_host_fp_environment() {
    math::forget_host_rounding();
#if defined(__aarch64__)
    __builtin_arm_wsr64("fpcr", 0);
#endif
}

std::vector<std::string> oracle_row(const std::string& key) {
    std::ifstream in(VITREO_ISA_CORNER_EXPECTED);
    EXPECT_TRUE(in.good()) << VITREO_ISA_CORNER_EXPECTED;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind(key, 0) != 0) continue;
        std::istringstream words(line.substr(key.size()));
        std::vector<std::string> out;
        for (std::string w; words >> w;) out.push_back(w);
        return out;
    }
    ADD_FAILURE() << "no oracle row " << key;
    return {};
}

u64 field(const std::vector<std::string>& row, const std::string& name) {
    for (const auto& w : row) {
        if (w.rfind(name + "=", 0) == 0) return std::stoull(w.substr(name.size() + 1), nullptr, 16);
    }
    ADD_FAILURE() << "no field " << name;
    return 0;
}

} // namespace

class JitParity64IsaCorners : public JitParity64Test {
protected:
    void expect_both(u8 reg, u64 value) {
        ASSERT_TRUE(m_last_parity_ok);
        EXPECT_EQ(m_last_interp_cpu.gpr.get64(reg), value) << gpr_name64(reg);
        EXPECT_EQ(m_last_jit_cpu.gpr.get64(reg), value) << gpr_name64(reg);
    }
};

TEST_F(JitParity64IsaCorners, Cmpxchg32RegisterDestination) {
    for (const bool equal : {false, true}) {
        SCOPED_TRACE(equal);
        const auto row = oracle_row(equal ? "cmpxchg32 equal" : "cmpxchg32 unequal");
        check_parity({0x0F, 0xB1, 0xCB},  // cmpxchg ebx, ecx
            [&](CpuState& cpu) {
                cpu.gpr.set64(RAX, equal ? 0x11111111bbbbbbbbull : 0x1111111122222222ull);
                cpu.gpr.set64(RBX, 0xaaaaaaaabbbbbbbbull);
                cpu.gpr.set64(RCX, 0xccccccccddddddddull);
            }, true, false, true);
        expect_both(RBX, field(row, "dst"));
        expect_both(RAX, field(row, "acc"));
    }
}

TEST_F(JitParity64IsaCorners, Bswap16ClearsTheRegister) {
    const auto row = oracle_row("bswap16");
    check_parity({0x66, 0x0F, 0xC8},
        [](CpuState& cpu) { cpu.gpr.set64(RAX, 0x1122334455667788ull); }, true, false, true);
    expect_both(RAX, field(row, "rax"));
    check_parity({0x66, 0x41, 0x0F, 0xC9},
        [](CpuState& cpu) { cpu.gpr.set64(R9, 0x1122334455667788ull); }, true, false, true);
    expect_both(R9, field(row, "r9"));
}

TEST_F(JitParity64IsaCorners, DotProductNanSelection) {
    const auto name = [](u64 bits, u64 quiet, u32 sign) {
        if ((bits & quiet) != quiet) return std::string(".");
        std::ostringstream out;
        out << std::hex << (bits & 0xFF) << ((bits >> sign) != 0 ? "-" : "");
        return out.str();
    };
    for (const u8 imm : {u8{0xFF}, u8{0x31}, u8{0xC1}}) {
        for (int mask = 0; mask < 256; ++mask) {
            std::ostringstream key;
            key << "dpps_" << std::hex << unsigned(imm) << ' ' << (mask >> 4) << "0:";
            const auto row = oracle_row(key.str());
            ASSERT_EQ(row.size(), 16u);
            // The JIT stops compiling an address after nine rewrites.
            m_jit = std::make_unique<JitCompiler>(*m_memory);
            check_parity({0x66, 0x0F, 0x3A, 0x40, 0xC1, imm},
                [&](CpuState& cpu) {
                    for (int i = 0; i < 4; ++i) {
                        const u32 odd = (i & 1) != 0 ? 0x80000000u : 0u;
                        cpu.sse.xmm[0].u32_[i] = (mask >> i & 1) != 0
                            ? (0x7FC00001u + i) | odd : 0x3F800000u;
                        cpu.sse.xmm[1].u32_[i] = (mask >> (4 + i) & 1) != 0
                            ? (0x7FC00009u + i) | (odd ^ 0x80000000u) : 0x3F800000u;
                    }
                }, false, true);
            ASSERT_EQ(name(m_last_interp_cpu.sse.xmm[0].u32_[0], 0x7FC00000u, 31),
                      row[mask % 16]) << "imm " << unsigned(imm) << " mask " << mask;
        }
    }
    const auto row = oracle_row("dppd_31:");
    ASSERT_EQ(row.size(), 16u);
    for (int mask = 0; mask < 16; ++mask) {
        // The JIT stops compiling an address after nine rewrites.
        m_jit = std::make_unique<JitCompiler>(*m_memory);
        check_parity({0x66, 0x0F, 0x3A, 0x41, 0xC1, 0x31},
            [&](CpuState& cpu) {
                for (int i = 0; i < 2; ++i) {
                    const u64 odd = i != 0 ? 1ull << 63 : 0;
                    cpu.sse.xmm[0].u64_[i] = (mask >> i & 1) != 0
                        ? (0x7FF8000000000001ull + i) | odd : 0x3FF0000000000000ull;
                    cpu.sse.xmm[1].u64_[i] = (mask >> (2 + i) & 1) != 0
                        ? (0x7FF8000000000009ull + i) | (odd ^ (1ull << 63))
                        : 0x3FF0000000000000ull;
                }
            }, false, true);
        EXPECT_EQ(name(m_last_interp_cpu.sse.xmm[0].u64_[0], 0x7FF8000000000000ull, 63),
                  row[mask]) << "mask " << mask;
    }
}

// Every FMA3 form installs the SSE environment before it runs. The range that
// decided this once ended at VFMSUB132SS, so the 41 forms after it ran under
// whatever rounding, flush and NaN mode host code had left. The interpreter's
// FMA is the reference (checked on silicon by fma_nan_priority_probe).
TEST_F(JitParity64IsaCorners, EveryFmaFormOwnsTheFpEnvironment) {
    // The 0F 38 opcode rows 9x, Ax, Bx: 6/7 ADDSUB/SUBADD, 8-F the rest.
    for (const u8 row : {u8{0x90}, u8{0xA0}, u8{0xB0}}) {
        for (u8 low = 6; low < 16; ++low) {
            for (const u8 w : {u8{0x00}, u8{0x80}}) {
                const u8 op = static_cast<u8>(row | low);
                // vfm* xmm0, xmm2, xmm1
                const std::array<u8, 5> code{0xC4, 0xE2, static_cast<u8>(w | 0x69), op, 0xC1};
                for (const u32 mxcsr : {0x1F80u, 0x5F80u, 0x3F80u}) {  // nearest, up, down
                    SCOPED_TRACE(testing::Message() << "opcode " << std::hex << unsigned(op)
                                                    << " W " << unsigned(w) << " mxcsr " << mxcsr);
                    // The JIT stops compiling an address after nine rewrites.
                    m_jit = std::make_unique<JitCompiler>(*m_memory);
                    check_parity(code.data(), code.size(), [&](CpuState& cpu) {
                        cpu.sse.mxcsr = mxcsr;
                        for (int r = 0; r < 3; ++r) {
                            if (w != 0) {
                                cpu.sse.xmm[r].f64_[0] = 1.0 / (3.0 + r);
                                cpu.sse.xmm[r].u64_[1] = 0xFFF800000000000Aull + r;
                            } else {
                                cpu.sse.xmm[r].f32_[0] = 1.0f / (3.0f + static_cast<float>(r));
                                cpu.sse.xmm[r].u32_[1] = 0xFFC0000Au + r;
                                cpu.sse.xmm[r].f32_[2] = 1.0f / (7.0f + static_cast<float>(r));
                                cpu.sse.xmm[r].u32_[3] = r == 2 ? 0xFFC0000Du : 0x3F800000u;
                            }
                        }
                        enter_with_host_fp_environment();
                    }, false, true, true);
                }
            }
        }
    }
}
