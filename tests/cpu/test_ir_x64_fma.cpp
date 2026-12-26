// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_fma.cpp
/// @brief Scalar FMA3 of the x64 IR against the interpreter: every operand
///        order and sign, NaN selection, one rounding, the bits a VEX.128
///        scalar form keeps and the YMM half it clears.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <map>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

class IrX64Fma : public IrX64SseTest {
protected:
    /// VEX.LIG.66.0F38.W? opcode /r. `rm` < 0: `[rax + disp32]`.
    static std::vector<u8> encode(int opcode, bool dbl, int reg, int vvvv, int rm,
                                  i32 disp = 0) {
        std::vector<u8> code{
            0xC4,
            static_cast<u8>((reg < 8 ? 0x80 : 0) | 0x40 | (rm < 8 ? 0x20 : 0) | 0x02),
            static_cast<u8>((dbl ? 0x80 : 0) | ((~vvvv & 15) << 3) | 0x01),
            static_cast<u8>(opcode),
        };
        if (rm < 0) {
            code.push_back(static_cast<u8>(0x80 | ((reg & 7) << 3)));
            append_disp32(code, disp);
        } else {
            code.push_back(static_cast<u8>(0xC0 | ((reg & 7) << 3) | (rm & 7)));
        }
        return code;
    }

    /// The upper halves are not part of the shared comparison.
    void check_high(CompiledBlock& block, CpuState start, int dst,
                    const std::string& what) {
        const auto high = [&](u8 r) { return start.avx.ymm_high[r].u64_[0]; };
        for (u8 r = 0; r < 16; ++r) {
            start.avx.ymm_high[r].u64_[0] = 0x1111111111111111ull * (r + 1) | 1;
            start.avx.ymm_high[r].u64_[1] = ~u64{r};
        }
        CpuState got = start;
        ASSERT_EQ(test::execute_like_dispatcher(*jit, block, got), JitExecResult::Continue);
        for (u8 r = 0; r < 16; ++r) {
            EXPECT_EQ(got.avx.ymm_high[r].u64_[0], r == dst ? 0 : high(r))
                << what << " ymm" << int{r};
            EXPECT_EQ(got.avx.ymm_high[r].u64_[1], r == dst ? 0 : ~u64{r})
                << what << " ymm" << int{r};
        }
    }
};

// 132 at 99/9B/9D/9F, 213 at A9.., 231 at B9..: ADD, SUB, NMADD, NMSUB.
constexpr int kOpcodes[] = {0x99, 0x9B, 0x9D, 0x9F, 0xA9, 0xAB,
                            0xAD, 0xAF, 0xB9, 0xBB, 0xBD, 0xBF};

/// The three operands, every pair of special values against a rotating third.
template <typename Fn>
bool each_operand_set(bool dbl, Fn&& run) {
    const usize n = dbl ? kDoubleCount : kSingleCount;
    const auto value = [&](usize i) -> Vec {
        i %= n;
        return dbl ? Vec{kDoubles[i], 0xDDDDDDDD00000000ull | i}
                   : singles(kSingles[i], 0xDDDD0000u | u32(i), 0xBBBB0000u, u32(i));
    };
    for (usize i = 0; i < n; ++i)
        for (usize j = 0; j < n; ++j)
            for (usize k = 0; k < 3; ++k)
                if (!run(value(i), value(j), value(i + 7 * k + j / 2)))
                    return false;
    return true;
}

TEST_F(IrX64Fma, ScalarFormsMatchTheInterpreter) {
    struct Regs { int reg, vvvv, rm; };
    // Distinct, every aliasing pair, all the same, and XMM15 in each place.
    constexpr Regs kRegs[] = {{1, 2, 3}, {1, 1, 3}, {1, 2, 1}, {1, 2, 2},
                              {1, 1, 1}, {15, 2, 9}, {4, 15, 5}, {8, 9, 15}};
    for (int opcode : kOpcodes) {
        for (bool dbl : {false, true}) {
            for (const Regs r : kRegs) {
                const std::string what =
                    "op " + std::to_string(opcode) + (dbl ? " sd " : " ss ") +
                    std::to_string(r.reg) + "," + std::to_string(r.vvvv) + "," +
                    std::to_string(r.rm);
                SCOPED_TRACE(what);
                CompiledBlock* block =
                    prepare(encode(opcode, dbl, r.reg, r.vvvv, r.rm));
                ASSERT_NE(block, nullptr);
                const bool ok = each_operand_set(dbl, [&](Vec a, Vec b, Vec c) {
                    CpuState s = start_state();
                    set(s, r.reg, a);
                    set(s, r.vvvv, b);
                    set(s, r.rm, c);
                    return matches(*block, s, [&] { return what; });
                });
                if (!ok) break;
                check_high(*block, start_state(), r.reg, what);
            }
        }
    }
}

TEST_F(IrX64Fma, MemoryFormsAndMxcsr) {
    for (int opcode : kOpcodes) {
        for (bool dbl : {false, true}) {
            const std::string what =
                "op " + std::to_string(opcode) + (dbl ? " sd mem" : " ss mem");
            // Offset 0x21: these operands have no alignment rule.
            CompiledBlock* block = prepare(encode(opcode, dbl, 6, 7, -1, 0x21));
            ASSERT_NE(block, nullptr) << what;
            for (u32 mxcsr : {0x1F80u, 0x3F80u, 0x5F80u, 0x7F80u, 0x9FC0u}) {
                const bool ok = each_operand_set(dbl, [&](Vec a, Vec b, Vec c) {
                    CpuState s = start_state(mxcsr);
                    set(s, 6, a);
                    set(s, 7, b);
                    put(0x21, c);
                    return matches(*block, s, [&] { return what; });
                });
                if (!ok) break;
            }
        }
    }
}

// Results and exception flags of real processors, for every triple of eight
// special values (tools/oracle_probe/fma_exception_flags_probe.c).
TEST_F(IrX64Fma, ResultsAndFlagsMatchSilicon) {
    std::ifstream expected(std::string(VITREO_TEST_SOURCE_DIR) +
                           "/../oracle_data/fma_exception_flags_probe.expected");
    ASSERT_TRUE(expected.is_open());
    std::map<std::string, std::vector<std::array<u64, 5>>> rows;
    std::string line;
    while (std::getline(expected, line)) {
        char form[16];
        unsigned long long a, b, c, result, flags;
        ASSERT_EQ(std::sscanf(line.c_str(), "%15s %llx %llx %llx = %llx %llx", form,
                              &a, &b, &c, &result, &flags), 6) << line;
        rows[form].push_back({a, b, c, result, flags});
    }
    ASSERT_EQ(rows.size(), 3u);
    for (const auto& [form, cases] : rows) {
        ASSERT_EQ(cases.size(), 512u) << form;
        // 231: xmm1 = +-(xmm2 * xmm3) +- xmm1.
        CompiledBlock* block = prepare(encode(form == "fnmsub.s" ? 0xBF : 0xB9,
                                              form == "fmadd.d", 1, 2, 3));
        ASSERT_NE(block, nullptr) << form;
        for (const auto& [a, b, c, result, flags] : cases) {
            CpuState s = start_state();
            set(s, 2, {a, 0});
            set(s, 3, {b, 0});
            set(s, 1, {c, 0});
            math::discard_sse_exceptions();
            ASSERT_EQ(test::execute_like_dispatcher(*jit, *block, s),
                      JitExecResult::Continue);
            s.sse.mxcsr |= math::harvest_sse_exceptions();
            EXPECT_EQ(s.sse.xmm[1].u64_[0], result)
                << form << std::hex << ' ' << a << ' ' << b << ' ' << c;
            EXPECT_EQ(s.sse.mxcsr & 0x3F, flags)
                << form << std::hex << ' ' << a << ' ' << b << ' ' << c;
            if (HasFailure()) break;
        }
    }
}

TEST_F(IrX64Fma, FaultingLoadLeavesTheStateAlone) {
    // mulsd xmm5, xmm1; vfmadd213sd xmm1, xmm2, [rbx + 8]: the first commits.
    Asm code;
    code.rr(0xF2, {0x0F, 0x59}, 5, 1);
    code.raw({0xC4, 0xE2, 0xE9, 0xA9, 0x4B, 0x08});
    CompiledBlock* block = prepare(code.bytes);
    ASSERT_NE(block, nullptr);
    CpuState s = start_state();
    set(s, 1, {kDoubles[1], 7});
    set(s, 5, {kDoubles[20], 9});
    matches(*block, s, [] { return std::string{"fault"}; });
}

TEST_F(IrX64Fma, ChainsKeepTheirRegisters) {
    // Horner's rule over xmm1, with coefficients from memory and registers.
    Asm code;
    const auto add = [&](std::vector<u8> v) {
        code.bytes.insert(code.bytes.end(), v.begin(), v.end());
    };
    code.mem(0xF2, {0x0F, 0x10}, 4, 0, 0x00);        // movsd xmm4, [rax]
    add(encode(0xA9, true, 4, 1, -1, 0x08));         // 213: xmm4 = xmm1*xmm4 + m
    add(encode(0xA9, true, 4, 1, -1, 0x10));
    add(encode(0xAD, true, 4, 1, 6));                // fnmadd213
    code.rr(0xF2, {0x0F, 0x58}, 4, 1);               // addsd xmm4, xmm1
    add(encode(0xB9, true, 5, 4, 1));                // 231: xmm5 += xmm4*xmm1
    code.mem(0xF2, {0x0F, 0x11}, 5, 0, 0x40);        // movsd [rax+40h], xmm5
    CompiledBlock* block = prepare(code.bytes);
    ASSERT_NE(block, nullptr);
    put(0, {0x3FC5555555555555ull, 0xBFD0000000000000ull});
    put(0x10, {0x3FE0000000000000ull, 0});
    for (usize i = 0; i < kDoubleCount; ++i) {
        CpuState s = start_state();
        set(s, 1, {kDoubles[i], 3});
        set(s, 5, {kDoubles[(i + 5) % kDoubleCount], 4});
        set(s, 6, {0x3FF0000000000000ull, 5});
        if (!matches(*block, s, [] { return std::string{"chain"}; })) break;
    }
}

}  // namespace
#endif
