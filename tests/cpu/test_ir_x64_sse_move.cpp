// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_sse_move.cpp
/// @brief SSE conversions, moves between register files, half-register moves,
///        lane inserts and extracts, byte shifts, variable shifts and PTEST of
///        the x64 IR against the interpreter.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

constexpr u32 kDefault = 0x1F80;
constexpr u32 kModes[] = {0x1F80, 0x3F80, 0x5F80, 0x7F80, 0x9FC0, 0x1FC0};

/// What the operands of a form hold.
enum class In : u8 { Single, Double, Int };

/// `reg, rm` and `reg, [mem]`, where either side may be a GPR.
struct Move {
    const char* name;
    int pfx;
    std::vector<int> op;
    In in;
    int bytes;                    ///< of the memory operand; 16 is aligned
    std::vector<int> imms{-1};
    bool w{false};                ///< REX.W
    bool reg_gpr{false};          ///< ModRM.reg names a GPR
    bool rm_gpr{false};           ///< ModRM.rm names a GPR
    bool register_form{true};
    bool memory_form{true};
};

const std::vector<int> kLanes{0, 1, 2, 3, 7, 0xF6};
const std::vector<int> kBytes{0, 1, 4, 7, 8, 12, 15, 16, 19, 31, 32, 0xFF};

const std::vector<Move>& moves() {
    static const std::vector<Move> all{
        {"cvtdq2ps", 0, {0x0F, 0x5B}, In::Int, 16},
        {"cvtps2dq", 0x66, {0x0F, 0x5B}, In::Single, 16},
        {"cvttps2dq", 0xF3, {0x0F, 0x5B}, In::Single, 16},
        {"cvtpd2dq", 0xF2, {0x0F, 0xE6}, In::Double, 16},
        {"cvttpd2dq", 0x66, {0x0F, 0xE6}, In::Double, 16},
        {"cvtdq2pd", 0xF3, {0x0F, 0xE6}, In::Int, 8},
        {"cvtps2pd", 0, {0x0F, 0x5A}, In::Single, 8},
        {"cvtpd2ps", 0x66, {0x0F, 0x5A}, In::Double, 16},
        {"cvtss2sd", 0xF3, {0x0F, 0x5A}, In::Single, 4},
        {"cvtsd2ss", 0xF2, {0x0F, 0x5A}, In::Double, 8},
        {"cvtss2si", 0xF3, {0x0F, 0x2D}, In::Single, 4, {-1}, false, true},
        {"cvtss2si r64", 0xF3, {0x0F, 0x2D}, In::Single, 4, {-1}, true, true},
        {"cvttss2si", 0xF3, {0x0F, 0x2C}, In::Single, 4, {-1}, false, true},
        {"cvttss2si r64", 0xF3, {0x0F, 0x2C}, In::Single, 4, {-1}, true, true},
        {"cvtsd2si", 0xF2, {0x0F, 0x2D}, In::Double, 8, {-1}, false, true},
        {"cvtsd2si r64", 0xF2, {0x0F, 0x2D}, In::Double, 8, {-1}, true, true},
        {"cvttsd2si", 0xF2, {0x0F, 0x2C}, In::Double, 8, {-1}, false, true},
        {"cvttsd2si r64", 0xF2, {0x0F, 0x2C}, In::Double, 8, {-1}, true, true},
        {"cvtsi2ss", 0xF3, {0x0F, 0x2A}, In::Int, 4, {-1}, false, false, true},
        {"cvtsi2ss r64", 0xF3, {0x0F, 0x2A}, In::Int, 8, {-1}, true, false, true},
        {"cvtsi2sd", 0xF2, {0x0F, 0x2A}, In::Int, 4, {-1}, false, false, true},
        {"cvtsi2sd r64", 0xF2, {0x0F, 0x2A}, In::Int, 8, {-1}, true, false, true},

        {"movd xmm, r32", 0x66, {0x0F, 0x6E}, In::Int, 4, {-1}, false, false, true},
        {"movq xmm, r64", 0x66, {0x0F, 0x6E}, In::Int, 8, {-1}, true, false, true},
        {"movd r32, xmm", 0x66, {0x0F, 0x7E}, In::Int, 4, {-1}, false, false, true},
        {"movq r64, xmm", 0x66, {0x0F, 0x7E}, In::Int, 8, {-1}, true, false, true},
        {"movq xmm, xmm/m64", 0xF3, {0x0F, 0x7E}, In::Int, 8},
        {"movq xmm/m64, xmm", 0x66, {0x0F, 0xD6}, In::Int, 8},

        {"movhlps/movlps", 0, {0x0F, 0x12}, In::Int, 8},
        {"movlhps/movhps", 0, {0x0F, 0x16}, In::Int, 8},
        {"movlps store", 0, {0x0F, 0x13}, In::Int, 8, {-1}, false, false, false, false},
        {"movhps store", 0, {0x0F, 0x17}, In::Int, 8, {-1}, false, false, false, false},
        {"movlpd", 0x66, {0x0F, 0x12}, In::Int, 8, {-1}, false, false, false, false},
        {"movhpd", 0x66, {0x0F, 0x16}, In::Int, 8, {-1}, false, false, false, false},
        {"movlpd store", 0x66, {0x0F, 0x13}, In::Int, 8, {-1}, false, false, false, false},
        {"movhpd store", 0x66, {0x0F, 0x17}, In::Int, 8, {-1}, false, false, false, false},
        {"movddup", 0xF2, {0x0F, 0x12}, In::Int, 8},
        {"movsldup", 0xF3, {0x0F, 0x12}, In::Int, 16},
        {"movshdup", 0xF3, {0x0F, 0x16}, In::Int, 16},
        {"movntps", 0, {0x0F, 0x2B}, In::Int, 16, {-1}, false, false, false, false},
        {"movntpd", 0x66, {0x0F, 0x2B}, In::Int, 16, {-1}, false, false, false, false},
        {"movntdq", 0x66, {0x0F, 0xE7}, In::Int, 16, {-1}, false, false, false, false},
        {"movntdqa", 0x66, {0x0F, 0x38, 0x2A}, In::Int, 16, {-1}, false, false, false, false},
        {"lddqu", 0xF2, {0x0F, 0xF0}, In::Int, 1, {-1}, false, false, false, false},

        {"psllw", 0x66, {0x0F, 0xF1}, In::Int, 16}, {"pslld", 0x66, {0x0F, 0xF2}, In::Int, 16},
        {"psllq", 0x66, {0x0F, 0xF3}, In::Int, 16}, {"psrlw", 0x66, {0x0F, 0xD1}, In::Int, 16},
        {"psrld", 0x66, {0x0F, 0xD2}, In::Int, 16}, {"psrlq", 0x66, {0x0F, 0xD3}, In::Int, 16},
        {"psraw", 0x66, {0x0F, 0xE1}, In::Int, 16}, {"psrad", 0x66, {0x0F, 0xE2}, In::Int, 16},
        {"pshufb", 0x66, {0x0F, 0x38, 0x00}, In::Int, 16},
        {"ptest", 0x66, {0x0F, 0x38, 0x17}, In::Int, 16},
        {"palignr", 0x66, {0x0F, 0x3A, 0x0F}, In::Int, 16, kBytes},

        {"pinsrb", 0x66, {0x0F, 0x3A, 0x20}, In::Int, 1, kLanes, false, false, true},
        {"pinsrw", 0x66, {0x0F, 0xC4}, In::Int, 2, kLanes, false, false, true},
        {"pinsrd", 0x66, {0x0F, 0x3A, 0x22}, In::Int, 4, kLanes, false, false, true},
        {"pinsrq", 0x66, {0x0F, 0x3A, 0x22}, In::Int, 8, kLanes, true, false, true},
        {"pextrb", 0x66, {0x0F, 0x3A, 0x14}, In::Int, 1, kLanes, false, false, true},
        {"pextrw", 0x66, {0x0F, 0xC5}, In::Int, 2, kLanes, false, true, false, true, false},
        {"pextrw 3a", 0x66, {0x0F, 0x3A, 0x15}, In::Int, 2, kLanes, false, false, true},
        {"pextrd", 0x66, {0x0F, 0x3A, 0x16}, In::Int, 4, kLanes, false, false, true},
        {"pextrq", 0x66, {0x0F, 0x3A, 0x16}, In::Int, 8, kLanes, true, false, true},
        {"extractps", 0x66, {0x0F, 0x3A, 0x17}, In::Int, 4, kLanes, false, false, true},
    };
    return all;
}

struct Pair { Vec a, b; };
usize pair_count(const Move& m) {
    return m.in == In::Single ? kSingleCount * 3 : m.in == In::Double ? kDoubleCount * 3
                                                                      : kIntCount * kIntCount;
}
Pair pair_at(const Move& m, usize n) {
    if (m.in == In::Double) {
        const auto v = [](usize i) { return kDoubles[i % kDoubleCount]; };
        return {{v(n + 3), v(n + 9)}, {v(n), v(n + 1 + n / kDoubleCount)}};
    }
    if (m.in == In::Single) {
        const auto v = [](usize i) { return kSingles[i % kSingleCount]; };
        return {singles(v(n + 3), v(n + 5), v(n + 7), v(n + 13)),
                singles(v(n), v(n + 1 + n / kSingleCount), v(n + 2), v(n + 9))};
    }
    const usize i = n / kIntCount, j = n % kIntCount;
    const auto v = [](usize k) { return kInts[k % kIntCount]; };
    Pair p{singles(v(i), v(i + 3), v(i + 7), v(i + 5)),
           singles(v(j), v(j + 5), v(j + 2), v(j + 9))};
    // Shift counts below, at and past each element size, and selectors.
    static constexpr u64 kCounts[] = {0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64};
    if (n % 3 == 1) p.b = {kCounts[j], 0xFFFFFFFFFFFFFFFFull};
    if (n % 3 == 2) p.b = {0x8003020F0A810004ull ^ (j * 0x0101), 0x0C1B00FF7F0E0D0Bull};
    // PTEST: src within dst, src outside dst, and neither.
    if (n % 7 == 3) p.b = p.a;
    if (n % 7 == 5) p.b = {~p.a.lo, ~p.a.hi};
    if (n % 11 == 4) p.b = {};
    return p;
}

class IrX64SseMoves : public IrX64SseTest {
protected:
    void sweep(const Move& m, int imm, int reg, int rm, bool memory, u32 mxcsr,
               usize stride = 1) {
        Asm code;
        if (memory) code.mem(m.pfx, m.op, reg, 0, 0x40, imm, m.w);
        else code.rr(m.pfx, m.op, reg, rm, imm, m.w);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr) << m.name << " " << reg << ", "
                                  << (memory ? "[mem]" : std::to_string(rm));
        for (usize n = 0; n < pair_count(m); n += stride) {
            const Pair p = pair_at(m, n);
            CpuState s = start_state(mxcsr);
            if (m.reg_gpr) s.gpr.set64(static_cast<u8>(reg), p.a.lo);
            else set(s, reg, p.a);
            if (!memory) {
                if (m.rm_gpr) s.gpr.set64(static_cast<u8>(rm), p.b.lo);
                else set(s, rm, p.b);
            }
            for (usize at = 0; at < kDataWindow; at += 16) put(at, {~p.b.lo, ~p.b.hi});
            put(0x40, p.b);
            const auto what = [&] {
                char line[200];
                std::snprintf(line, sizeof line,
                              "%s reg=%d rm=%d imm=%d a=%016llx:%016llx b=%016llx:%016llx",
                              m.name, reg, memory ? -1 : rm, imm,
                              (unsigned long long)p.a.hi, (unsigned long long)p.a.lo,
                              (unsigned long long)p.b.hi, (unsigned long long)p.b.lo);
                return std::string(line);
            };
            if (!matches(*block, s, what)) return;
        }
    }
};

TEST_F(IrX64SseMoves, RegisterFormsMatchTheInterpreter) {
    for (const Move& m : moves()) {
        if (!m.register_form) continue;
        for (const int imm : m.imms) {
            sweep(m, imm, 6, 5, false, kDefault);
            sweep(m, imm, 9, 14, false, kDefault, 3);
            sweep(m, imm, 15, 2, false, kDefault, 3);
            sweep(m, imm, 7, 15, false, kDefault, 3);
            if (!m.reg_gpr && !m.rm_gpr) sweep(m, imm, 3, 3, false, kDefault, 3);
        }
    }
}

TEST_F(IrX64SseMoves, MemoryFormsMatchTheInterpreter) {
    for (const Move& m : moves()) {
        if (!m.memory_form) continue;
        for (const int imm : m.imms) {
            sweep(m, imm, 6, 0, true, kDefault);
            sweep(m, imm, 15, 0, true, kDefault, 3);
        }
    }
}

TEST_F(IrX64SseMoves, ConversionsFollowMxcsr) {
    for (const Move& m : moves()) {
        if (std::strncmp(m.name, "cvt", 3) != 0) continue;
        for (const u32 mxcsr : kModes) sweep(m, -1, 6, 5, false, mxcsr);
    }
}

// Only the 16-byte operands that are not LDDQU's must be aligned.
TEST_F(IrX64SseMoves, FaultingOperandsLeaveTheStateAlone) {
    for (const Move& m : moves()) {
        if (!m.memory_form) continue;
        for (const auto& [base, disp] : std::initializer_list<std::pair<int, i32>>{
                 {0, 0x44}, {0, 0x41}, {3, 0x40}, {3, 0x48}}) {
            Asm code;
            code.rr(0, {0x0F, 0x57}, 5, 6);          // xorps xmm5, xmm6
            code.rr(0x66, {0x0F, 0xFE}, 7, 5);       // paddd xmm7, xmm5
            code.mem(m.pfx, m.op, 7, base, disp, m.imms.front(), m.w);
            code.rr(0, {0x0F, 0x57}, 6, 7);
            CompiledBlock* block = prepare(code.bytes);
            ASSERT_NE(block, nullptr) << m.name;
            CpuState s = start_state();
            set(s, 7, singles(0x3F800000, 0x40000000, 0x40400000, 0x40800000));
            set(s, 5, singles(1, 2, 3, 4));
            set(s, 6, singles(5, 6, 7, 8));
            for (usize at = 0; at < kDataWindow; at += 16)
                put(at, singles(0x3F800000, 0x3F000000, 0x3E800000, 0x3E000000));
            matches(*block, s, [&] {
                return std::string(m.name) + " [r" + std::to_string(base) + "+" +
                       std::to_string(disp) + "]";
            });
        }
    }
}

TEST_F(IrX64SseMoves, ByteShiftsOfTheWholeRegister) {
    for (const int digit : {3, 7}) {                 // PSRLDQ, PSLLDQ
        for (const int count : kBytes) {
            for (const int reg : {3, 9, 15}) {
                Asm code;
                code.rr(0x66, {0x0F, 0x73}, digit, reg, count);
                CompiledBlock* block = prepare(code.bytes);
                ASSERT_NE(block, nullptr);
                CpuState s = start_state();
                set(s, reg, {0x1122334455667788ull, 0x99AABBCCDDEEFF01ull});
                matches(*block, s, [&] {
                    return "shift /" + std::to_string(digit) + " by " + std::to_string(count);
                });
            }
        }
    }
}

// PTEST defines all six flags; every condition over the four ZF/CF outcomes.
TEST_F(IrX64SseMoves, EveryConditionReadsPtest) {
    const Vec a{0x00FF00FF00FF00FFull, 0x1ull};
    for (const Vec b : {Vec{}, Vec{0xFFull, 0x1ull}, Vec{0xFF00ull, 0}, Vec{~0ull, ~0ull}}) {
        for (int cc = 0; cc < 16; ++cc) {
            for (const bool jump : {false, true}) {
                Asm code;
                code.rr(0x66, {0x0F, 0x38, 0x17}, 3, 5);
                if (jump) {
                    code.raw({0x0F, 0x80 | cc});
                    append_disp32(code.bytes, 0x800);
                    code.rr(0, {0x0F, 0x57}, 3, 5);
                } else {
                    code.rr(0, {0x0F, 0x90 | cc}, 0, 9);            // setcc r9b
                    code.rr(0, {0x0F, 0x40 | cc}, 6, 7, -1, true);  // cmovcc rsi, rdi
                }
                CompiledBlock* block = prepare(code.bytes);
                ASSERT_NE(block, nullptr);
                CpuState s = start_state();
                set(s, 3, a);
                set(s, 5, b);
                s.flags.rflags = 0x202 | 0x8D5;
                if (!matches(*block, s, [&] { return "cc " + std::to_string(cc); })) return;
            }
        }
    }
}

}  // namespace
#endif
