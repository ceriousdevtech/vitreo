// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_bits_atomics.cpp
/// @brief x64 integer instructions on the IR against the interpreter: bit
///        tests, bit counts, shifts and rotates by CL, the wide multiplies,
///        BMI2 shifts, exchanges and the LOCKed read-modify-writes.
///
/// Every case runs alone and inside a block whose earlier instructions define
/// the flags and whose later ones read them.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

constexpr GuestAddr kReadOnly = kData + 0x40000;
constexpr int kLock = 0xF0;

constexpr u64 kValues[] = {
    0ull, 1ull, 2ull, 0x7Full, 0x80ull, 0x8000ull, 0x10000ull, 0x7FFFFFFFull,
    0x80000000ull, 0xFFFFFFFFull, 0x100000000ull, 0x8000000000000000ull,
    0x7FFFFFFFFFFFFFFFull, ~0ull, 0xC3A55A3C12345678ull, 0xFFFFFFFF80000001ull,
};
constexpr u64 kCounts[] = {0, 1, 2, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 255,
                           0xABCDEF0123456700ull, 0xFFFFFFFFFFFFFF21ull};

class IrX64IntegerOps : public IrX64SseTest {
protected:
    void SetUp() override {
        IrX64SseTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        ASSERT_TRUE(memory.map_region(kReadOnly, 0x1000, MemoryProtection::Read));
    }

    struct Regs { u64 rcx, rdx, rax{kData}; };

    /// `code` alone, then between a flag definition and readers of every
    /// flag, from each register pair; `[rax+0x100]` holds each of `cells`.
    void expect(const Asm& code, const std::string& name, const std::vector<Regs>& regs,
                const std::vector<u64>& cells = {0x1122334455667788ull}) {
        for (const int cc : {-1, 0, 2, 4, 6, 8, 10, 12}) {
            Asm block;
            if (cc >= 0) block.rr(0, {0x01}, 6, 7);             // add edi, esi
            block.bytes.insert(block.bytes.end(), code.bytes.begin(), code.bytes.end());
            if (cc >= 0) {
                block.rr(0, {0x0F, 0x90 | cc}, 0, 9);            // setcc r9b
                block.rr(0, {0x0F, 0x40 | cc}, 10, 7, -1, true); // cmovcc r10, rdi
                block.rr(0, {0x01}, 2, 11, -1, true);            // add r11, rdx
            }
            CompiledBlock* native = prepare(block.bytes);
            ASSERT_NE(native, nullptr) << name;
            for (const Regs& r : regs) {
                for (const u64 cell : cells) {
                    CpuState s = start_state();
                    s.gpr.set64(0, r.rax);
                    s.gpr.set64(1, r.rcx);
                    s.gpr.set64(2, r.rdx);
                    s.flags.rflags = (r.rcx ^ cell) & 2 ? 0x202 : 0xAD7;
                    for (usize at = 0; at < kDataWindow; at += 16)
                        put(at, {cell + at, ~cell - at});
                    if (!matches(*native, s, [&] {
                            char line[160];
                            std::snprintf(line, sizeof line,
                                          " cc=%d rax=%llx rcx=%llx rdx=%llx cell=%llx", cc,
                                          static_cast<unsigned long long>(r.rax),
                                          static_cast<unsigned long long>(r.rcx),
                                          static_cast<unsigned long long>(r.rdx),
                                          static_cast<unsigned long long>(cell));
                            return name + line;
                        })) return;
                }
            }
        }
    }
    static std::vector<Regs> cross(const auto& rcx, const auto& rdx) {
        std::vector<Regs> out;
        for (const u64 c : rcx) for (const u64 d : rdx) out.push_back({c, d});
        return out;
    }
    static std::vector<u64> cells() { return {std::begin(kValues), std::end(kValues)}; }
};

struct Width { int bits; int pfx; bool w; };
constexpr Width kWordUp[] = {{16, 0x66, false}, {32, 0, false}, {64, 0, true}};

std::string label(const char* name, int bits, const char* form) {
    return std::string(name) + std::to_string(bits) + " " + form;
}

/// `lock` in front of what `emit` appends.
Asm locked(bool lock, const std::function<void(Asm&)>& emit) {
    Asm a;
    if (lock) a.raw({kLock});
    emit(a);
    return a;
}

TEST_F(IrX64IntegerOps, BitTestsOnRegisters) {
    struct Form { const char* name; int op, digit; };
    const std::vector<Regs> regs = cross(kCounts, kValues);
    for (const Form f : {Form{"bt", 0xA3, 4}, Form{"bts", 0xAB, 5},
                         Form{"btr", 0xB3, 6}, Form{"btc", 0xBB, 7}}) {
        for (const Width w : kWordUp) {
            expect(Asm{}.rr(w.pfx, {0x0F, f.op}, 1, 2, -1, w.w),
                   label(f.name, w.bits, "rdx, rcx"), regs);
            expect(Asm{}.rr(w.pfx, {0x0F, f.op}, 1, 1, -1, w.w),
                   label(f.name, w.bits, "rcx, rcx"), regs);
            for (const int imm : {0, 1, 7, 15, 16, 31, 32, 63, 200})
                expect(Asm{}.rr(w.pfx, {0x0F, 0xBA}, f.digit, 2, imm, w.w),
                       label(f.name, w.bits, "rdx, ") + std::to_string(imm),
                       cross(std::vector<u64>{0}, kValues));
        }
    }
}

// A register offset addresses a bit string of any length, in both directions.
TEST_F(IrX64IntegerOps, BitTestsInMemory) {
    struct Form { const char* name; int op, digit; };
    std::vector<Regs> regs;
    for (const i64 at : {0, 1, 15, 16, 31, 33, 63, 64, 100, 1000, -1, -16, -33, -64, -65, -2000})
        for (const u64 high : {0ull, 0xFFFF0000ull, 0x1234567800000000ull})
            regs.push_back({static_cast<u64>(at) ^ high, 0});
    for (const Form f : {Form{"bt", 0xA3, 4}, Form{"bts", 0xAB, 5},
                         Form{"btr", 0xB3, 6}, Form{"btc", 0xBB, 7}}) {
        for (const Width w : kWordUp) {
            std::vector<Regs> in_window;
            for (const Regs& r : regs) {
                const i64 at = w.bits == 16   ? static_cast<i16>(r.rcx)
                             : w.bits == 32 ? static_cast<i32>(r.rcx)
                                            : static_cast<i64>(r.rcx);
                if (at >= -2048 && at < 1024) in_window.push_back(r);
            }
            for (const bool lock : {false, true}) {
                if (lock && f.digit == 4) continue;
                const char* form = lock ? "lock [rax+100], rcx" : "[rax+100], rcx";
                expect(locked(lock, [&](Asm& a) {
                           a.mem(w.pfx, {0x0F, f.op}, 1, 0, 0x100, -1, w.w);
                       }), label(f.name, w.bits, form), in_window,
                       {0ull, 0xC3A55A3C12345678ull});
                // Unaligned, across a 16-byte boundary.
                expect(locked(lock, [&](Asm& a) {
                           a.mem(w.pfx, {0x0F, f.op}, 1, 0, 0x10F, -1, w.w);
                       }), label(f.name, w.bits, "[rax+10f], rcx"), in_window);
                for (const int imm : {0, 5, w.bits - 1})
                    expect(locked(lock, [&](Asm& a) {
                               a.mem(w.pfx, {0x0F, 0xBA}, f.digit, 0, 0x100, imm, w.w);
                           }), label(f.name, w.bits, "[rax+100], ") + std::to_string(imm),
                           {{0, 0}}, cells());
                for (const u64 base : {kNoPage, kReadOnly})
                    expect(locked(lock, [&](Asm& a) {
                               a.mem(w.pfx, {0x0F, f.op}, 1, 0, 0x100, -1, w.w);
                           }), label(f.name, w.bits, "faulting"), {{3, 0, base}});
            }
        }
    }
}

TEST_F(IrX64IntegerOps, BitCounts) {
    struct Form { const char* name; int f3, op; };
    std::vector<u64> values = cells();
    for (int bit = 0; bit < 64; bit += 3) {
        values.push_back(1ull << bit);
        values.push_back(~0ull << bit);
        values.push_back((1ull << bit) | 0x8000000000008000ull);
    }
    for (const Form f : {Form{"bsf", 0, 0xBC}, Form{"bsr", 0, 0xBD}, Form{"tzcnt", 0xF3, 0xBC},
                         Form{"lzcnt", 0xF3, 0xBD}, Form{"popcnt", 0xF3, 0xB8}}) {
        for (const Width w : kWordUp) {
            const auto form = [&](int dst, int src, bool from_memory) {
                Asm a;
                if (w.pfx != 0) a.raw({w.pfx});
                if (from_memory) a.mem(f.f3, {0x0F, f.op}, dst, src, 0x100, -1, w.w);
                else a.rr(f.f3, {0x0F, f.op}, dst, src, -1, w.w);
                return a;
            };
            const auto regs = cross(values, std::vector<u64>{0xDEADBEEF01234567ull});
            expect(form(2, 1, false), label(f.name, w.bits, "rdx, rcx"), regs);
            expect(form(1, 1, false), label(f.name, w.bits, "rcx, rcx"), regs);
            expect(form(9, 1, false), label(f.name, w.bits, "r9, rcx"), regs);
            expect(form(2, 0, true), label(f.name, w.bits, "rdx, [rax+100]"),
                   {{0, 0xDEADBEEF01234567ull}}, values);
            expect(form(2, 0, true), label(f.name, w.bits, "faulting"), {{0, 1, kNoPage}});
        }
    }
}

TEST_F(IrX64IntegerOps, ShiftsAndRotatesByCl) {
    struct Form { const char* name; int digit; };
    for (const Form f : {Form{"rol", 0}, Form{"ror", 1}, Form{"shl", 4}, Form{"shr", 5},
                         Form{"sar", 7}}) {
        for (const Width w : {Width{8, 0, false}, Width{16, 0x66, false}, Width{32, 0, false},
                              Width{64, 0, true}}) {
            const int op = w.bits == 8 ? 0xD2 : 0xD3;
            // OF of a count above one and AF are the tiers' own for the narrow
            // records (JitParityTest covers what they agree on).
            m_ignore_flags = f.digit >= 4 && w.bits != 64 ? 0x810 : 0;
            const auto regs = cross(kCounts, kValues);
            expect(Asm{}.rr(w.pfx, {op}, f.digit, 2, -1, w.w), label(f.name, w.bits, "rdx, cl"),
                   regs);
            expect(Asm{}.rr(w.pfx, {op}, f.digit, 1, -1, w.w), label(f.name, w.bits, "rcx, cl"),
                   regs);
            expect(Asm{}.mem(w.pfx, {op}, f.digit, 0, 0x100, -1, w.w),
                   label(f.name, w.bits, "[rax+100], cl"),
                   cross(kCounts, std::vector<u64>{0}), {0, 1, 0xC3A55A3C12345678ull, ~0ull});
            for (const u64 base : {kNoPage, kReadOnly})
                expect(Asm{}.mem(w.pfx, {op}, f.digit, 0, 0x100, -1, w.w),
                       label(f.name, w.bits, "faulting"), {{3, 0, base}, {0, 0, base}});
        }
    }
    m_ignore_flags = 0;
}

// A count of zero writes the destination back: no flag moves, but a read-only
// page faults (tools/oracle_probe/shift_zero_count_write_probe.c).
TEST_F(IrX64IntegerOps, ZeroImmediateCountsStillWrite) {
    for (const int digit : {0, 1, 2, 3, 4, 5, 7}) {
        for (const Width w : {Width{8, 0, false}, Width{16, 0x66, false}, Width{32, 0, false},
                              Width{64, 0, true}}) {
            const Asm code = Asm{}.mem(w.pfx, {w.bits == 8 ? 0xC0 : 0xC1}, digit, 0, 0x100,
                                       0, w.w);
            expect(code, label("/" , digit, "zero count"), {{0, 0}, {0, 0, kReadOnly},
                                                            {0, 0, kNoPage}});
        }
    }
}

TEST_F(IrX64IntegerOps, WideMultiplies) {
    struct Form { const char* name; int digit; };
    for (const Form f : {Form{"mul", 4}, Form{"imul", 5}}) {
        for (const bool w : {false, true}) {
            const int bits = w ? 64 : 32;
            std::vector<Regs> regs;
            for (const u64 a : kValues)
                for (const u64 c : kValues) regs.push_back({c, 0x1111222233334444ull, a});
            expect(Asm{}.rr(0, {0xF7}, f.digit, 1, -1, w), label(f.name, bits, "rcx"), regs);
            expect(Asm{}.rr(0, {0xF7}, f.digit, 0, -1, w), label(f.name, bits, "rax"), regs);
            expect(Asm{}.rr(0, {0xF7}, f.digit, 2, -1, w), label(f.name, bits, "rdx"), regs);
            expect(Asm{}.mem(0, {0xF7}, f.digit, 0, 0x100, -1, w),
                   label(f.name, bits, "[rax+100]"), {{0, 0}}, cells());
            expect(Asm{}.mem(0, {0xF7}, f.digit, 0, 0x100, -1, w),
                   label(f.name, bits, "faulting"), {{0, 0, kNoPage}});
        }
    }
}

TEST_F(IrX64IntegerOps, ByteSwapAndFlaglessShifts) {
    const auto regs = cross(kCounts, kValues);
    for (const bool w : {false, true}) {
        for (const int reg : {1, 2, 9}) {
            Asm a;
            const int rex = (w ? 0x48 : 0x40) | (reg >= 8 ? 1 : 0);
            if (rex != 0x40) a.raw({rex});
            expect(a.raw({0x0F, 0xC8 | (reg & 7)}), label("bswap", w ? 64 : 32, "r"),
                   cross(kValues, std::vector<u64>{0x0102030405060708ull}));
        }
        // VEX.LZ.pp.0F38.W F7 /r: r, r/m, vvvv.
        struct Form { const char* name; int pp; };
        for (const Form f : {Form{"shlx", 1}, Form{"sarx", 2}, Form{"shrx", 3}}) {
            const auto vex = [&](int count) {
                return (w ? 0x80 : 0) | ((~count & 15) << 3) | f.pp;
            };
            expect(Asm{}.raw({0xC4, 0xE2, vex(1), 0xF7, 0xF2}),       // esi, edx, ecx
                   label(f.name, w ? 64 : 32, "rsi, rdx, rcx"), regs);
            expect(Asm{}.raw({0xC4, 0xE2, vex(1), 0xF7, 0xC9}),       // ecx, ecx, ecx
                   label(f.name, w ? 64 : 32, "rcx, rcx, rcx"), regs);
            expect(Asm{}.raw({0xC4, 0x62, vex(9), 0xF7, 0x80, 0, 1, 0, 0}),  // r8, [rax+100], r9
                   label(f.name, w ? 64 : 32, "r8, [rax+100], r9"), {{0, 0}, {0, 0, kNoPage}},
                   cells());
        }
        for (const int imm : {0, 1, 13, 31, 32, 45, 63, 130}) {
            expect(Asm{}.raw({0xC4, 0xE3, (w ? 0x80 : 0) | 0x7B, 0xF0, 0xF2, imm}),
                   label("rorx", w ? 64 : 32, "rsi, rdx, ") + std::to_string(imm), regs);
            expect(Asm{}.raw({0xC4, 0xE3, (w ? 0x80 : 0) | 0x7B, 0xF0, 0xB0, 0, 1, 0, 0, imm}),
                   label("rorx", w ? 64 : 32, "rsi, [rax+100], ") + std::to_string(imm),
                   {{0, 0}, {0, 0, kNoPage}}, cells());
        }
    }
}

constexpr Width kAnyWidth[] = {{8, 0, false}, {16, 0x66, false}, {32, 0, false}, {64, 0, true}};

/// Displacements from RAX: aligned, unaligned inside 16 bytes, across a
/// 16-byte and a cache-line boundary.
constexpr i32 kPlaces[] = {0x100, 0x103, 0x10D, 0x13F};

TEST_F(IrX64IntegerOps, ExchangesWithMemory) {
    struct Form { const char* name; std::vector<int> byte, word; };
    for (const Form& f : {Form{"xchg", {0x86}, {0x87}}, Form{"xadd", {0x0F, 0xC0}, {0x0F, 0xC1}},
                          Form{"cmpxchg", {0x0F, 0xB0}, {0x0F, 0xB1}}}) {
        for (const Width w : kAnyWidth) {
            for (const bool lock : {false, true}) {
                for (const int reg : {2, 0, 9}) {
                    for (const i32 disp : kPlaces) {
                        const Asm code = locked(lock, [&](Asm& a) {
                            a.mem(w.pfx, w.bits == 8 ? f.byte : f.word, reg, 0, disp, -1, w.w);
                        });
                        const std::string name =
                            label(f.name, w.bits, lock ? "locked r" : "r") +
                            std::to_string(reg) + " at " + std::to_string(disp);
                        // The accumulator is the address: a few cells equal it.
                        expect(code, name, cross(std::vector<u64>{0}, kValues),
                               {0, kData, kData - 0x100, 0xC3A55A3C12345678ull, ~0ull});
                    }
                }
                for (const u64 base : {kNoPage, kReadOnly, kData + 0x1000 - 0x100 - 1})
                    expect(locked(lock, [&](Asm& a) {
                               a.mem(w.pfx, w.bits == 8 ? f.byte : f.word, 2, 0, 0x100, -1, w.w);
                           }), label(f.name, w.bits, "faulting"), {{0, 5, base}});
            }
        }
    }
}

// CMPXCHG with the accumulator away from the address, so that both outcomes
// and every relation of the two sides occur.
TEST_F(IrX64IntegerOps, CompareExchangeOutcomes) {
    for (const Width w : kAnyWidth) {
        const std::vector<int> op{0x0F, w.bits == 8 ? 0xB0 : 0xB1};
        for (const bool lock : {false, true}) {
            Asm code;
            code.rr(0, {0x89}, 0, 6, -1, true);     // mov rsi, rax
            code.rr(0, {0x89}, 1, 0, -1, true);     // mov rax, rcx
            if (lock) code.raw({kLock});
            code.mem(w.pfx, op, 2, 6, 0x100, -1, w.w);
            std::vector<Regs> regs;
            for (const u64 c : kValues) regs.push_back({c, 0x99AABBCCDDEEFF00ull});
            expect(code, label("cmpxchg", w.bits, "[rsi+100], rdx"), regs, cells());
        }
        for (const auto& [dst, src] : std::initializer_list<std::pair<int, int>>{
                 {1, 2}, {2, 1}, {0, 2}, {1, 0}, {1, 1}, {9, 2}}) {
            std::vector<Regs> regs;
            for (const u64 a : kValues)
                for (const u64 c : kValues) regs.push_back({c, 0x99AABBCCDDEEFF00ull, a});
            expect(Asm{}.rr(w.pfx, op, src, dst, -1, w.w),
                   label("cmpxchg", w.bits, "r") + std::to_string(dst) + ", r" +
                       std::to_string(src), regs);
        }
    }
}

TEST_F(IrX64IntegerOps, ExchangesOfRegisters) {
    const auto regs = cross(kValues, kValues);
    for (const Width w : kAnyWidth) {
        for (const auto& [a, b] : std::initializer_list<std::pair<int, int>>{
                 {1, 2}, {2, 1}, {1, 1}, {9, 1}, {0, 2}}) {
            const std::string form = "r" + std::to_string(b) + ", r" + std::to_string(a);
            expect(Asm{}.rr(w.pfx, {w.bits == 8 ? 0x86 : 0x87}, a, b, -1, w.w),
                   label("xchg", w.bits, form.c_str()), regs);
            expect(Asm{}.rr(w.pfx, {0x0F, w.bits == 8 ? 0xC0 : 0xC1}, a, b, -1, w.w),
                   label("xadd", w.bits, form.c_str()), regs);
        }
    }
    expect(Asm{}.raw({0x91}), "xchg eax, ecx", regs);
    expect(Asm{}.raw({0x48, 0x92}), "xchg rax, rdx", regs);
    expect(Asm{}.raw({0x49, 0x91}), "xchg rax, r9", regs);
}

TEST_F(IrX64IntegerOps, LockedArithmetic) {
    struct Form { const char* name; int reg_op, digit; };
    const auto at = [&](const Width w, const std::vector<int>& op, int reg, i32 disp,
                        const std::vector<int>& imm) {
        return locked(true, [&](Asm& a) {
            a.mem(w.pfx, op, reg, 0, disp, -1, w.w);
            for (int b : imm) a.raw({b});
        });
    };
    for (const Form f : {Form{"add", 0x00, 0}, Form{"or", 0x08, 1}, Form{"and", 0x20, 4},
                         Form{"sub", 0x28, 5}, Form{"xor", 0x30, 6}}) {
        for (const Width w : kAnyWidth) {
            const bool byte = w.bits == 8;
            for (const i32 disp : kPlaces) {
                const std::string where = " at " + std::to_string(disp);
                expect(at(w, {f.reg_op | (byte ? 0 : 1)}, 2, disp, {}),
                       label(f.name, w.bits, "rdx") + where,
                       cross(std::vector<u64>{0}, kValues), cells());
                for (const int imm : {0, 1, 0x7F, 0x80, 0xFF})
                    expect(at(w, {byte ? 0x80 : 0x83}, f.digit, disp, {imm}),
                           label(f.name, w.bits, "imm8 ") + std::to_string(imm) + where,
                           {{0, 0}}, cells());
            }
            if (!byte) {
                const std::vector<int> imm = w.bits == 16 ? std::vector<int>{0x34, 0x92}
                                                          : std::vector<int>{0x78, 0x56, 0x34, 0x92};
                expect(at(w, {0x81}, f.digit, 0x100, imm), label(f.name, w.bits, "imm32"),
                       {{0, 0}}, cells());
            }
            for (const u64 base : {kNoPage, kReadOnly})
                expect(at(w, {f.reg_op | (byte ? 0 : 1)}, 2, 0x100, {}),
                       label(f.name, w.bits, "faulting"), {{0, 7, base}});
        }
    }
    struct Unary { const char* name; int op, digit; };
    for (const Unary f : {Unary{"inc", 0xFE, 0}, Unary{"dec", 0xFE, 1}, Unary{"not", 0xF6, 2}}) {
        for (const Width w : kAnyWidth) {
            for (const i32 disp : kPlaces)
                expect(at(w, {f.op | (w.bits == 8 ? 0 : 1)}, f.digit, disp, {}),
                       label(f.name, w.bits, "at ") + std::to_string(disp),
                       {{0, 0}, {2, 0}}, cells());
            for (const u64 base : {kNoPage, kReadOnly})
                expect(at(w, {f.op | (w.bits == 8 ? 0 : 1)}, f.digit, 0x100, {}),
                       label(f.name, w.bits, "faulting"), {{0, 7, base}});
        }
    }
}

// Values live across the atomics and counts: their lowering must leave every
// other register alone, whichever arm it takes.
TEST_F(IrX64IntegerOps, ValuesSurviveTheAtomics) {
    for (const i32 disp : {0x100, 0x10D}) {
        Asm code;
        code.rr(0, {0x01}, 6, 7, -1, true);                       // add rdi, rsi
        code.rr(0, {0x89}, 7, 10, -1, true);                      // mov r10, rdi
        code.rr(0, {0x01}, 1, 10, -1, true);                      // add r10, rcx
        code.raw({kLock}).mem(0, {0x0F, 0xC1}, 2, 0, disp);       // lock xadd [rax+d], edx
        code.rr(0, {0x01}, 2, 10, -1, true);                      // add r10, rdx
        code.rr(0xF3, {0x0F, 0xB8}, 8, 10, -1, true);             // popcnt r8, r10
        code.raw({kLock}).mem(0, {0x01}, 8, 0, disp + 16, -1, true);  // lock add [..], r8
        code.rr(0, {0x0F, 0xBD}, 11, 10, -1, true);               // bsr r11, r10
        code.rr(0, {0x11}, 8, 7);                                 // adc edi, r8d
        code.mem(0, {0x87}, 7, 0, disp + 32, -1, true);           // xchg [..], rdi
        code.rr(0, {0x0F, 0x58}, 1, 2);                           // addps xmm1, xmm2
        code.raw({kLock}).mem(0, {0xFF}, 0, 0, disp + 64);        // lock inc dword [..]
        code.rr(0, {0x0F, 0x58}, 1, 3);                           // addps xmm1, xmm3
        code.rr(0, {0x0F, 0x92}, 0, 9);                           // setb r9b
        expect(code, "mixed at " + std::to_string(disp), cross(kValues, kValues));
    }
}

}  // namespace
#endif
