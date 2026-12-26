// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_sse_fp.cpp
/// @brief Every single-instruction SSE floating-point, compare, shuffle and
///        MOVSS form of the x64 IR against the interpreter.
///
/// Each form runs in its register shapes (distinct, both operands the same,
/// REX registers, XMM15, which has no host register of its own) and from
/// memory, over every pair of the special values, in several MXCSR modes.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

enum class Lanes : u8 { Single, Double, Int };

/// One `xmm, xmm/m` instruction.
struct Form {
    const char* name;
    int pfx;
    std::vector<int> op;
    Lanes lanes;
    int bytes;                       ///< of a memory operand; 16 is aligned
    std::vector<int> imms{-1};
    bool gpr_dst{false};             ///< MOVMSK: r32, xmm; no memory form
};

const std::vector<int> kPredicates{0, 1, 2, 3, 4, 5, 6, 7, 0xF8 | 1};
const std::vector<int> kShuffles{0x00, 0x1B, 0xE4, 0x4E, 0xB1, 0x39, 0x93,
                                 0xFF, 0x55, 0xAA, 0xA0, 0xF5, 0x44, 0xEE,
                                 0x88, 0xDD, 0xD8, 0x50, 0xFA, 0xC6, 0x27};

const std::vector<Form>& forms() {
    static const std::vector<Form> all{
        {"addps", 0, {0x0F, 0x58}, Lanes::Single, 16},
        {"subps", 0, {0x0F, 0x5C}, Lanes::Single, 16},
        {"mulps", 0, {0x0F, 0x59}, Lanes::Single, 16},
        {"divps", 0, {0x0F, 0x5E}, Lanes::Single, 16},
        {"minps", 0, {0x0F, 0x5D}, Lanes::Single, 16},
        {"maxps", 0, {0x0F, 0x5F}, Lanes::Single, 16},
        {"sqrtps", 0, {0x0F, 0x51}, Lanes::Single, 16},
        {"rsqrtps", 0, {0x0F, 0x52}, Lanes::Single, 16},
        {"rcpps", 0, {0x0F, 0x53}, Lanes::Single, 16},
        {"addss", 0xF3, {0x0F, 0x58}, Lanes::Single, 4},
        {"subss", 0xF3, {0x0F, 0x5C}, Lanes::Single, 4},
        {"mulss", 0xF3, {0x0F, 0x59}, Lanes::Single, 4},
        {"divss", 0xF3, {0x0F, 0x5E}, Lanes::Single, 4},
        {"minss", 0xF3, {0x0F, 0x5D}, Lanes::Single, 4},
        {"maxss", 0xF3, {0x0F, 0x5F}, Lanes::Single, 4},
        {"sqrtss", 0xF3, {0x0F, 0x51}, Lanes::Single, 4},
        {"rsqrtss", 0xF3, {0x0F, 0x52}, Lanes::Single, 4},
        {"rcpss", 0xF3, {0x0F, 0x53}, Lanes::Single, 4},
        {"haddps", 0xF2, {0x0F, 0x7C}, Lanes::Single, 16},
        {"cmpps", 0, {0x0F, 0xC2}, Lanes::Single, 16, kPredicates},
        {"cmpss", 0xF3, {0x0F, 0xC2}, Lanes::Single, 4, kPredicates},
        {"comiss", 0, {0x0F, 0x2F}, Lanes::Single, 4},
        {"ucomiss", 0, {0x0F, 0x2E}, Lanes::Single, 4},
        {"movss", 0xF3, {0x0F, 0x10}, Lanes::Single, 4},

        {"addpd", 0x66, {0x0F, 0x58}, Lanes::Double, 16},
        {"subpd", 0x66, {0x0F, 0x5C}, Lanes::Double, 16},
        {"mulpd", 0x66, {0x0F, 0x59}, Lanes::Double, 16},
        {"divpd", 0x66, {0x0F, 0x5E}, Lanes::Double, 16},
        {"minpd", 0x66, {0x0F, 0x5D}, Lanes::Double, 16},
        {"maxpd", 0x66, {0x0F, 0x5F}, Lanes::Double, 16},
        {"sqrtpd", 0x66, {0x0F, 0x51}, Lanes::Double, 16},
        {"addsd", 0xF2, {0x0F, 0x58}, Lanes::Double, 8},
        {"subsd", 0xF2, {0x0F, 0x5C}, Lanes::Double, 8},
        {"mulsd", 0xF2, {0x0F, 0x59}, Lanes::Double, 8},
        {"divsd", 0xF2, {0x0F, 0x5E}, Lanes::Double, 8},
        {"minsd", 0xF2, {0x0F, 0x5D}, Lanes::Double, 8},
        {"maxsd", 0xF2, {0x0F, 0x5F}, Lanes::Double, 8},
        {"sqrtsd", 0xF2, {0x0F, 0x51}, Lanes::Double, 8},
        {"haddpd", 0x66, {0x0F, 0x7C}, Lanes::Double, 16},
        {"cmppd", 0x66, {0x0F, 0xC2}, Lanes::Double, 16, kPredicates},
        {"cmpsd", 0xF2, {0x0F, 0xC2}, Lanes::Double, 8, kPredicates},
        {"comisd", 0x66, {0x0F, 0x2F}, Lanes::Double, 8},
        {"ucomisd", 0x66, {0x0F, 0x2E}, Lanes::Double, 8},
        {"movsd", 0xF2, {0x0F, 0x10}, Lanes::Double, 8},

        {"andnps", 0, {0x0F, 0x55}, Lanes::Int, 16},
        {"andnpd", 0x66, {0x0F, 0x55}, Lanes::Int, 16},
        {"pandn", 0x66, {0x0F, 0xDF}, Lanes::Int, 16},
        {"unpcklps", 0, {0x0F, 0x14}, Lanes::Int, 16},
        {"unpckhps", 0, {0x0F, 0x15}, Lanes::Int, 16},
        {"unpcklpd", 0x66, {0x0F, 0x14}, Lanes::Int, 16},
        {"unpckhpd", 0x66, {0x0F, 0x15}, Lanes::Int, 16},
        {"pshufd", 0x66, {0x0F, 0x70}, Lanes::Int, 16, kShuffles},
        {"pshuflw", 0xF2, {0x0F, 0x70}, Lanes::Int, 16, kShuffles},
        {"pshufhw", 0xF3, {0x0F, 0x70}, Lanes::Int, 16, kShuffles},
        {"shufps", 0, {0x0F, 0xC6}, Lanes::Int, 16, kShuffles},
        {"shufpd", 0x66, {0x0F, 0xC6}, Lanes::Int, 16, {0, 1, 2, 3, 0xFE}},
        {"movmskps", 0, {0x0F, 0x50}, Lanes::Single, 0, {-1}, true},
        {"movmskpd", 0x66, {0x0F, 0x50}, Lanes::Double, 0, {-1}, true},
        {"pmovmskb", 0x66, {0x0F, 0xD7}, Lanes::Int, 0, {-1}, true},
    };
    return all;
}

/// Operand pair `n` of a form: over all n, lane 0 sees every pair of values.
struct Pair { Vec a, b; };
usize pair_count(Lanes l) {
    return l == Lanes::Single ? kSingleCount * kSingleCount
         : l == Lanes::Double ? kDoubleCount * kDoubleCount
                              : kIntCount * kIntCount;
}
Pair pair_at(Lanes l, usize n) {
    if (l == Lanes::Double) {
        const auto v = [](usize i) { return kDoubles[i % kDoubleCount]; };
        const usize i = n / kDoubleCount, j = n % kDoubleCount;
        return {{v(i), v(i + 5)}, {v(j), v(j + 11)}};
    }
    const bool fp = l == Lanes::Single;
    const usize count = fp ? kSingleCount : kIntCount;
    const auto v = [&](usize i) {
        return fp ? kSingles[i % kSingleCount] : kInts[i % kIntCount];
    };
    const usize i = n / count, j = n % count;
    return {singles(v(i), v(i + 3), v(i + 7), v(i + 13)),
            singles(v(j), v(j + 5), v(j + 2), v(j + 9))};
}

class IrX64SseForms : public IrX64SseTest {
protected:
    /// `dst` and `src` name registers; src < 0 is `[rax + 0x40]`.
    void sweep(const Form& f, int imm, int dst, int src,
               std::initializer_list<u32> modes, usize stride = 1) {
        Asm code;
        if (src >= 0) code.rr(f.pfx, f.op, dst, src, imm);
        else code.mem(f.pfx, f.op, dst, 0, 0x40, imm);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr) << f.name << " xmm" << dst << ", " << src;
        const bool orders = f.op.back() == 0xC2 && ((imm & 7) == 3 || (imm & 7) == 7);
        const auto has_nan = [&](const Vec& v) {
            return f.lanes == Lanes::Double
                ? (v.lo << 1) > 0xFFE0000000000000ull || (v.hi << 1) > 0xFFE0000000000000ull
                : (v.lo << 33) >> 33 > 0x7F800000ull || (v.lo << 1) >> 33 > 0x7F800000ull ||
                  (v.hi << 33) >> 33 > 0x7F800000ull || (v.hi << 1) >> 33 > 0x7F800000ull;
        };
        for (const u32 mxcsr : modes) {
            for (usize n = 0; n < pair_count(f.lanes); n += stride) {
                const Pair p = pair_at(f.lanes, n);
                CpuState s = start_state(mxcsr);
                if (!f.gpr_dst) set(s, dst, p.a);
                if (src >= 0) set(s, src, p.b);
                for (usize at = 0; at < kDataWindow; at += 16)
                    put(at, {~p.b.lo, ~p.b.hi});
                put(0x40, p.b);
                m_ignore_mxcsr = orders && (has_nan(p.a) || has_nan(p.b))
                                     ? kSelfCompareDenormal : 0;
                const auto what = [&] {
                    char line[160];
                    std::snprintf(line, sizeof line,
                                  "%s dst=%d src=%d imm=%d a=%016llx:%016llx "
                                  "b=%016llx:%016llx", f.name, dst, src, imm,
                                  (unsigned long long)p.a.hi, (unsigned long long)p.a.lo,
                                  (unsigned long long)p.b.hi, (unsigned long long)p.b.lo);
                    return std::string(line);
                };
                if (!matches(*block, s, what)) return;
            }
        }
    }
};

constexpr u32 kDefault = 0x1F80;
constexpr u32 kRoundDown = 0x3F80, kRoundUp = 0x5F80, kTruncate = 0x7F80;
constexpr u32 kFtzDaz = 0x9FC0, kDazOnly = 0x1FC0, kFtzOnly = 0x9F80;

TEST_F(IrX64SseForms, RegisterFormsMatchTheInterpreter) {
    for (const Form& f : forms())
        for (const int imm : f.imms) {
            sweep(f, imm, 3, 5, {kDefault});
            sweep(f, imm, 3, 3, {kDefault}, 7);
            sweep(f, imm, 9, 14, {kDefault}, 5);
            sweep(f, imm, 15, 2, {kDefault}, 5);
            sweep(f, imm, 6, 15, {kDefault}, 5);
        }
}

TEST_F(IrX64SseForms, MemoryFormsMatchTheInterpreter) {
    for (const Form& f : forms()) {
        if (f.bytes == 0) continue;
        for (const int imm : f.imms) {
            sweep(f, imm, 3, -1, {kDefault}, 3);
            sweep(f, imm, 15, -1, {kDefault}, 11);
        }
    }
}

// Rounding, DAZ and FTZ come from MXCSR; the block installs them once.
TEST_F(IrX64SseForms, MxcsrModesMatchTheInterpreter) {
    for (const Form& f : forms()) {
        if (f.lanes == Lanes::Int || f.gpr_dst) continue;
        const int imm = f.imms.front();
        sweep(f, imm, 3, 5, {kRoundDown, kRoundUp, kTruncate, kFtzDaz,
                             kDazOnly, kFtzOnly, kDefault}, 2);
    }
}

// A sticky bit that is already set stays set and changes nothing.
TEST_F(IrX64SseForms, StickyBitsAccumulate) {
    for (const Form& f : forms()) {
        if (f.lanes == Lanes::Int || f.gpr_dst) continue;
        sweep(f, f.imms.front(), 3, 5, {kDefault | 0x3F, kDefault | 0x20}, 13);
    }
}

// Legacy SSE m128 operands are #GP off a 16-byte boundary (SDM Vol. 2, "Type 4"
// for these forms); the m32 and m64 operands have no such rule. Neither a
// misaligned nor an unmapped operand may leave anything behind.
TEST_F(IrX64SseForms, FaultingOperandsLeaveTheStateAlone) {
    for (const Form& f : forms()) {
        if (f.bytes == 0) continue;
        const int imm = f.imms.front();
        for (const auto& [base, disp] : std::initializer_list<std::pair<int, i32>>{
                 {0, 0x44}, {0, 0x41}, {3, 0x40}, {3, 0x48}}) {
            Asm code;
            // A register the block has already changed is part of the state.
            code.rr(0, {0x0F, 0x57}, 5, 6);          // xorps xmm5, xmm6
            code.rr(0x66, {0x0F, 0xFE}, 3, 5);       // paddd xmm3, xmm5
            code.mem(f.pfx, f.op, 3, base, disp, imm);
            code.rr(0, {0x0F, 0x57}, 6, 3);
            CompiledBlock* block = prepare(code.bytes);
            ASSERT_NE(block, nullptr) << f.name;
            CpuState s = start_state();
            set(s, 3, singles(0x3F800000, 0x40000000, 0x40400000, 0x40800000));
            set(s, 5, singles(1, 2, 3, 4));
            set(s, 6, singles(5, 6, 7, 8));
            for (usize at = 0; at < kDataWindow; at += 16)
                put(at, singles(0x3F800000, 0x3F000000, 0x3E800000, 0x3E000000));
            matches(*block, s, [&] {
                return std::string(f.name) + " [r" + std::to_string(base) + "+" +
                       std::to_string(disp) + "]";
            });
        }
    }
}

TEST_F(IrX64SseForms, MovssStoresFourBytes) {
    for (const int src : {3, 9, 15}) {
        for (const i32 disp : {0x40, 0x41, 0x43, 0x4D}) {
            Asm code;
            code.mem(0xF3, {0x0F, 0x11}, src, 0, disp);
            CompiledBlock* block = prepare(code.bytes);
            ASSERT_NE(block, nullptr);
            CpuState s = start_state();
            set(s, src, {0x1122334455667788ull, 0x99AABBCCDDEEFF00ull});
            matches(*block, s, [&] { return "movss [rax+" + std::to_string(disp) + "]"; });
        }
        Asm code;
        code.mem(0xF3, {0x0F, 0x11}, src, 3, 0);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr);
        matches(*block, start_state(), [] { return std::string("movss to nowhere"); });
    }
    // The register spelling of the store opcode.
    Asm code;
    code.rr(0xF3, {0x0F, 0x11}, 5, 3);
    CompiledBlock* block = prepare(code.bytes);
    ASSERT_NE(block, nullptr);
    matches(*block, start_state(), [] { return std::string("movss xmm3, xmm5 (0F 11)"); });
}

// The IR has no #XM of its own. With an exception MINPS can raise unmasked the
// block hands itself to the interpreter before its first instruction.
TEST_F(IrX64SseForms, UnmaskedMinMaxLeavesBeforeTheFirstInstruction) {
    Asm code;
    code.rr(0, {0x0F, 0x57}, 5, 6);                  // xorps xmm5, xmm6
    code.rr(0, {0x0F, 0x5D}, 3, 5);                  // minps xmm3, xmm5
    code.rr(0, {0x0F, 0x5F}, 3, 7);                  // maxps xmm3, xmm7
    CompiledBlock* block = prepare(code.bytes);
    ASSERT_NE(block, nullptr);
    struct Case { u32 mxcsr; JitExecResult result; };
    for (const Case c : {Case{0x1F80, JitExecResult::Continue},
                         Case{0x1F00, JitExecResult::Unsupported},     // IM
                         Case{0x1E80, JitExecResult::Unsupported},     // DM
                         Case{0x0F80, JitExecResult::Continue}}) {     // PM only
        for (const u32 lane : {0x3F800000u, 0x7FC00001u, 0x00000001u}) {
            CpuState s = start_state(c.mxcsr);
            set(s, 3, singles(lane, 0x40000000, 0x40400000, 0x40800000));
            set(s, 5, singles(0x3F800000, 0x3F800000, 0, 0));
            set(s, 6, {});
            JitExecResult result{};
            matches(*block, s, [&] { return "lane " + std::to_string(lane); }, &result);
            EXPECT_EQ(result, c.result) << std::hex << c.mxcsr;
        }
    }
}

}  // namespace
#endif
