// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_sse_blocks.cpp
/// @brief SSE code in whole blocks: XMM registers kept in host registers
///        across instructions, against the interpreter.
///
/// What can go wrong between instructions is state, not arithmetic: a guest
/// register whose newest value is only in a host register when an access
/// faults, a side exit leaves, a condition or carry helper runs, or the block
/// loops; and EFLAGS a vector compare wrote.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"
#include "core/cpu/jit/ir/ir_passes.hpp"

#include <random>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

constexpr int kXorps = 0x57, kMovups = 0x10;

class IrX64SseBlocks : public IrX64SseTest {
protected:
    void SetUp() override {
        IrX64SseTest::SetUp();
        for (usize at = 0; at < kDataWindow; at += 16) {
            const u32 n = static_cast<u32>(at / 16);
            put(at, singles(0x3F800000u + (n << 20), 0x40000000u ^ (n << 31),
                            0xC0400000u + (n << 18), 0x3E99999Au + n));
        }
    }

    void expect_block(const Asm& code, const char* name, u64 rcx = 5) {
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr) << name;
        for (const u64 rflags : {0x202ull, 0xAD7ull, 0x246ull, 0x203ull}) {
            CpuState s = start_state();
            for (int x = 0; x < 16; ++x)
                set(s, x, singles(kSingles[x], kSingles[(x * 3 + 1) % kSingleCount],
                                  0x40000000u + static_cast<u32>(x), 0x3F000000u));
            s.gpr.set64(1, rcx);
            s.flags.rflags = rflags;
            matches(*block, s, [&] { return std::string(name); });
        }
    }
};

/// jcc rel32 to a place outside the block.
void leave_if(Asm& code, int cc) {
    code.raw({0x0F, 0x80 | cc});
    const i64 target = 0x800;
    append_disp32(code.bytes, target - static_cast<i64>(code.bytes.size()) - 4);
}
/// jcc rel32 to the block's own start.
void loop_if(Asm& code, int cc) {
    code.raw({0x0F, 0x80 | cc});
    append_disp32(code.bytes, -static_cast<i64>(code.bytes.size()) - 4);
}

TEST_F(IrX64SseBlocks, EveryConditionReadsAVectorCompare) {
    for (const int op : {0x2E, 0x2F}) {
        for (const int pfx : {0, 0x66}) {
            for (int cc = 0; cc < 16; ++cc) {
                for (const auto& [a, b] : std::initializer_list<std::pair<u32, u32>>{
                         {0x3F800000, 0x40000000}, {0x40000000, 0x3F800000},
                         {0x3F800000, 0x3F800000}, {0x7FC00001, 0x3F800000},
                         {0x7F800003, 0x3F800000}, {0x80000000, 0x00000000}}) {
                    CpuState s = start_state();
                    set(s, 3, singles(a, a, 0, 0));
                    set(s, 5, singles(b, b, 0, 0));
                    const auto what = [&] {
                        return "op " + std::to_string(op) + " cc " + std::to_string(cc);
                    };
                    Asm set_code;
                    set_code.rr(pfx, {0x0F, op}, 3, 5);
                    set_code.rr(0, {0x0F, 0x90 | cc}, 0, 9);        // setcc r9b
                    set_code.rr(0, {0x0F, 0x40 | cc}, 6, 7, -1, true); // cmovcc rsi,rdi
                    CompiledBlock* block = prepare(set_code.bytes);
                    ASSERT_NE(block, nullptr);
                    if (!matches(*block, s, what)) return;

                    Asm jump_code;
                    jump_code.rr(pfx, {0x0F, op}, 3, 5);
                    leave_if(jump_code, cc);
                    jump_code.rr(0, {0x0F, kXorps}, 3, 5);
                    block = prepare(jump_code.bytes);
                    ASSERT_NE(block, nullptr);
                    if (!matches(*block, s, what)) return;

                    Asm last_code;
                    last_code.rr(pfx, {0x0F, op}, 3, 5);
                    leave_if(last_code, cc);
                    block = prepare(last_code.bytes);
                    ASSERT_NE(block, nullptr);
                    if (!matches(*block, s, what)) return;
                }
            }
        }
    }
}

// A compare whose flags nothing reads still sets the sticky exception bits,
// and must not be folded into its neighbour.
TEST_F(IrX64SseBlocks, DeadComparesStillSignal) {
    for (const int op : {0x2E, 0x2F}) {
        Asm code;
        code.rr(0, {0x0F, op}, 3, 5);
        code.rr(0, {0x0F, op}, 6, 7);
        for (const u32 v : {0x7FC00001u, 0x7F800003u, 0x00000001u, 0x3F800000u}) {
            CpuState s = start_state();
            set(s, 3, singles(0x3F800000, 0, 0, 0));
            set(s, 5, singles(v, 0, 0, 0));
            set(s, 6, singles(0x3F800000, 0, 0, 0));
            set(s, 7, singles(0x3F800000, 0, 0, 0));
            CompiledBlock* block = prepare(code.bytes);
            ASSERT_NE(block, nullptr);
            matches(*block, s, [&] { return "operand " + std::to_string(v); });
        }
    }
}

// An aligned access shows that its address is a multiple of 16, so another one
// a multiple of 16 bytes away from it needs no check of its own. Every other
// address does, and raises #GP(0) where the interpreter does (Intel SDM Vol. 2
// MOVAPS).
TEST_F(IrX64SseBlocks, AlignmentIsCheckedOncePerAddress) {
    const auto proven = [&] {
        usize n = 0;
        for (const ir::Inst& in : jit->ir_block().insts) n += in.mem.align_proven;
        return n;
    };
    const auto run = [&](const char* name, const Asm& a, usize expected) {
        CompiledBlock* block = prepare(a.bytes);
        ASSERT_NE(block, nullptr) << name;
        // One value per register read is what makes two addresses comparable.
        if (ir::pass_enabled(ir::Pass::RegisterReadReuse))
            EXPECT_EQ(proven(), expected) << name;
        for (const u64 base : {0x40ull, 0x48ull, 0x41ull}) {
            for (const u64 index : {0ull, 8ull, 4ull}) {
                CpuState s = start_state();
                for (usize at = 0; at < kDataWindow; at += 16)
                    put(at, singles(0x3F800000, 0x40000000, 0x3F000000, 0xC0400000));
                s.gpr.set64(1, kData + base);
                s.gpr.set64(2, index);
                matches(*block, s, [&] {
                    return std::string(name) + " base+" + std::to_string(base) +
                           " index " + std::to_string(index);
                });
            }
        }
    };
    const std::vector<int> movaps{0x0F, 0x28}, store{0x0F, 0x29}, addps{0x0F, 0x58};
    Asm same;
    same.mem(0, movaps, 1, 1, 0).mem(0, addps, 1, 1, 0x20).mem(0, store, 1, 1, 0x10);
    run("16 bytes apart", same, 2);
    Asm other;
    other.mem(0, movaps, 1, 1, 0).mem(0, movaps, 2, 1, 8).mem(0, movaps, 3, 1, 0x18);
    run("8 bytes apart", other, 1);
    Asm moved;
    moved.mem(0, movaps, 1, 1, 0).raw({0x48, 0x01, 0xD1});   // add rcx, rdx
    moved.mem(0, movaps, 2, 1, 0).mem(0, store, 2, 1, 0x10);
    run("the base moves", moved, 1);
    Asm joined;
    joined.raw({0x48, 0x85, 0xD2});                          // test rdx, rdx
    const usize over = joined.skip(0x4);                     // jz over
    joined.mem(0, movaps, 1, 1, 0).land(over);
    joined.mem(0, movaps, 2, 1, 0x10).mem(0, movaps, 3, 1, 0x20);
    run("a branch around the first", joined, 1);
    // movaps xmm1, [rcx+rdx] ; movaps xmm2, [rcx+rdx+16] ; movaps xmm3, [rcx+rdx*2]
    Asm indexed;
    indexed.raw({0x0F, 0x28, 0x0C, 0x11}).raw({0x0F, 0x28, 0x54, 0x11, 0x10});
    indexed.raw({0x0F, 0x28, 0x1C, 0x51});
    run("base plus index", indexed, 1);
    // A constant address: the operands are the page's own bytes past the code.
    for (const int at : {0x100, 0x108}) {
        Asm constant;
        const int next = 7;
        constant.raw({0x0F, 0x28, 0x0D});                    // movaps xmm1, [rip+d]
        append_disp32(constant.bytes, static_cast<u32>(at - next));
        constant.mem(0, store, 1, 0, 0x30);
        run(at % 16 == 0 ? "constant, aligned" : "constant, misaligned", constant,
            at % 16 == 0 ? 1 : 0);
    }
}

TEST_F(IrX64SseBlocks, HomesSurviveSideExitsHelpersAndLoops) {
    {
        Asm code;                                     // a side exit with new values
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {0x39}, 1, 2);                     // cmp edx, ecx
        leave_if(code, 0x7);
        code.rr(0, {0x0F, 0x59}, 3, 6);
        code.rr(0, {0x0F, 0x2F}, 3, 5);
        leave_if(code, 0x2);
        code.rr(0, {0x0F, 0x5C}, 7, 3);
        expect_block(code, "side exits");
    }
    {
        Asm code;                                     // INC keeps CF: a carry capture
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {0xFF}, 0, 1);                     // inc ecx
        code.rr(0, {0x0F, 0x59}, 3, 5);
        code.rr(0, {0x0F, 0x2E}, 3, 7);
        code.rr(0, {0xFF}, 1, 2);                     // dec edx
        code.rr(0, {0x0F, 0x58}, 7, 3);
        expect_block(code, "inc and dec between");
    }
    {
        Asm code;                                     // incoming flags, evaluated lazily
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {0x0F, 0x9F}, 0, 9);               // setg r9b
        code.rr(0, {0x0F, 0x58}, 3, 6);
        code.rr(0, {0x0F, 0x46}, 6, 7);               // cmovbe esi, edi
        code.rr(0, {0x0F, 0x58}, 3, 15);
        expect_block(code, "condition helpers between");
    }
    {
        Asm code;                                     // a self loop
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.mem(0, {0x0F, 0x59}, 6, 0, 0x20);
        code.rr(0, {0x0F, kXorps}, 15, 3);
        code.mem(0, {0x0F, 0x29}, 15, 0, 0x60);
        code.rr(0, {0xFF}, 1, 1);                     // dec ecx
        loop_if(code, 0x5);
        expect_block(code, "loop", 9);
    }
    {
        Asm code;                                     // a loop closed by COMISS
        code.rr(0xF3, {0x0F, 0x58}, 3, 8);
        code.rr(0, {0x0F, 0x2F}, 3, 9);
        loop_if(code, 0x2);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr);
        CpuState s = start_state();
        set(s, 3, {});
        set(s, 8, singles(0x3F800000, 1, 2, 3));
        set(s, 9, singles(0x41000000, 1, 2, 3));
        matches(*block, s, [] { return std::string("comiss loop"); });
    }
    {
        Asm code;                                     // division: a call in the block
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {0x31}, 2, 2);                     // xor edx, edx
        code.mem(0, {0xF7}, 6, 0, 0x20);              // div dword [rax+20h]
        code.rr(0, {0x0F, 0x58}, 3, 6);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr);
        matches(*block, start_state(), [] { return std::string("division"); });
    }
}

/// A forward branch over the next `count` instructions.
struct Skip { usize at; usize to; };

/// One random instruction. RAX, RBX and RSP keep their values.
std::string add_random(Asm& code, std::mt19937& rng, usize index,
                       std::vector<Skip>& skips) {
    const auto pick = [&](u32 n) { return static_cast<int>(rng() % n); };
    static constexpr int kGprs[] = {1, 2, 5, 6, 7, 8, 9, 12, 13, 15};
    const auto gpr = [&] { return kGprs[pick(std::size(kGprs))]; };
    // A few registers, so that values flow, and the odd ones out.
    const auto xmm = [&] { return pick(4) == 0 ? pick(16) : 3 + pick(4); };
    struct V { const char* name; int pfx; std::vector<int> op; bool aligned; int imms; };
    static const std::vector<V> kVector{
        {"addps", 0, {0x0F, 0x58}, true, 0},  {"mulps", 0, {0x0F, 0x59}, true, 0},
        {"subps", 0, {0x0F, 0x5C}, true, 0},  {"divps", 0, {0x0F, 0x5E}, true, 0},
        {"minps", 0, {0x0F, 0x5D}, true, 0},  {"maxps", 0, {0x0F, 0x5F}, true, 0},
        {"sqrtps", 0, {0x0F, 0x51}, true, 0}, {"rcpps", 0, {0x0F, 0x53}, true, 0},
        {"rsqrtps", 0, {0x0F, 0x52}, true, 0},
        {"addss", 0xF3, {0x0F, 0x58}, false, 0}, {"mulss", 0xF3, {0x0F, 0x59}, false, 0},
        {"subss", 0xF3, {0x0F, 0x5C}, false, 0}, {"divss", 0xF3, {0x0F, 0x5E}, false, 0},
        {"minss", 0xF3, {0x0F, 0x5D}, false, 0}, {"sqrtss", 0xF3, {0x0F, 0x51}, false, 0},
        {"rsqrtss", 0xF3, {0x0F, 0x52}, false, 0},
        {"addsd", 0xF2, {0x0F, 0x58}, false, 0}, {"mulsd", 0xF2, {0x0F, 0x59}, false, 0},
        {"haddps", 0xF2, {0x0F, 0x7C}, true, 0},
        {"cmpps", 0, {0x0F, 0xC2}, true, 8},  {"cmpss", 0xF3, {0x0F, 0xC2}, false, 8},
        {"pshufd", 0x66, {0x0F, 0x70}, true, 256}, {"shufps", 0, {0x0F, 0xC6}, true, 256},
        {"pshuflw", 0xF2, {0x0F, 0x70}, true, 256},
        {"unpcklps", 0, {0x0F, 0x14}, true, 0}, {"unpckhps", 0, {0x0F, 0x15}, true, 0},
        {"unpcklpd", 0x66, {0x0F, 0x14}, true, 0},
        {"andps", 0, {0x0F, 0x54}, true, 0},  {"andnps", 0, {0x0F, 0x55}, true, 0},
        {"orps", 0, {0x0F, 0x56}, true, 0},   {"xorps", 0, {0x0F, kXorps}, true, 0},
        {"paddd", 0x66, {0x0F, 0xFE}, true, 0}, {"pcmpgtd", 0x66, {0x0F, 0x66}, true, 0},
        {"packssdw", 0x66, {0x0F, 0x6B}, true, 0},
        {"movaps", 0, {0x0F, 0x28}, true, 0}, {"movups", 0, {0x0F, kMovups}, false, 0},
        {"movss", 0xF3, {0x0F, 0x10}, false, 0}, {"movsd", 0xF2, {0x0F, 0x10}, false, 0},
        {"comiss", 0, {0x0F, 0x2F}, false, 0}, {"ucomiss", 0, {0x0F, 0x2E}, false, 0},
        {"comisd", 0x66, {0x0F, 0x2F}, false, 0},
        {"ptest", 0x66, {0x0F, 0x38, 0x17}, true, 0},
        {"pshufb", 0x66, {0x0F, 0x38, 0x00}, true, 0},
        {"cvtdq2ps", 0, {0x0F, 0x5B}, true, 0}, {"cvtps2dq", 0x66, {0x0F, 0x5B}, true, 0},
        {"cvttps2dq", 0xF3, {0x0F, 0x5B}, true, 0},
        {"cvtss2sd", 0xF3, {0x0F, 0x5A}, false, 0}, {"cvtsd2ss", 0xF2, {0x0F, 0x5A}, false, 0},
        {"cvtps2pd", 0, {0x0F, 0x5A}, false, 0}, {"cvtpd2ps", 0x66, {0x0F, 0x5A}, true, 0},
        {"cvtdq2pd", 0xF3, {0x0F, 0xE6}, false, 0},
        // Register forms: MOVHLPS and MOVLHPS.
        {"movlps", 0, {0x0F, 0x12}, false, 0}, {"movhps", 0, {0x0F, 0x16}, false, 0},
        {"psrld", 0x66, {0x0F, 0xD2}, true, 0},
    };
    // One access in 24 goes to the page that is not there.
    const auto base = [&] { return pick(24) == 0 ? 3 : 0; };
    const int kind = pick(24);
    if (kind < 11) {
        const V& v = kVector[static_cast<usize>(pick(static_cast<u32>(kVector.size())))];
        const int imm = v.imms ? pick(static_cast<u32>(v.imms)) : -1;
        if (pick(3) != 0) {
            const int d = xmm(), s = xmm();
            code.rr(v.pfx, v.op, d, s, imm);
            return std::string(v.name) + " xmm" + std::to_string(d) + ",xmm" +
                   std::to_string(s) + " imm " + std::to_string(imm);
        }
        const int d = xmm(), b = base();
        const i32 at = v.aligned ? 16 * pick(16) : 4 * pick(60);
        code.mem(v.pfx, v.op, d, b, at, imm);
        return std::string(v.name) + " xmm" + std::to_string(d) + ",[r" +
               std::to_string(b) + "+" + std::to_string(at) + "] imm " + std::to_string(imm);
    }
    if (kind < 14) {
        struct S { const char* name; int pfx; int op; int align; };
        static constexpr S kStores[] = {{"movaps", 0, 0x29, 16}, {"movups", 0, 0x11, 4},
                                        {"movss", 0xF3, 0x11, 4}, {"movsd", 0xF2, 0x11, 4}};
        const S& st = kStores[pick(4)];
        const int s = xmm(), b = base();
        const i32 at = st.align * pick(st.align == 16 ? 16 : 60);
        code.mem(st.pfx, {0x0F, st.op}, s, b, at);
        return std::string(st.name) + " [r" + std::to_string(b) + "+" + std::to_string(at) +
               "],xmm" + std::to_string(s);
    }
    const int d = gpr(), s = gpr(), cc = pick(16);
    const std::string regs = " r" + std::to_string(d) + ",r" + std::to_string(s);
    switch (kind) {
    case 14: {
        static constexpr int kAlu[] = {0x01, 0x29, 0x39, 0x31, 0x21, 0x85, 0x89};
        const int op = kAlu[pick(7)];
        code.rr(0, {op}, s, d, -1, pick(2) == 0);
        return "alu " + std::to_string(op) + regs;
    }
    case 15:
        code.rr(0, {0xFF}, pick(2), d);
        return "incdec r" + std::to_string(d);
    case 16: {
        const bool load = pick(2) == 0;
        const int b = base();
        const i32 at = 8 * pick(30);
        code.mem(0, {load ? 0x8B : 0x89}, d, b, at, -1, pick(2) == 0);
        return std::string(load ? "load r" : "store r") + std::to_string(d) + " [r" +
               std::to_string(b) + "+" + std::to_string(at) + "]";
    }
    case 17:
        code.rr(0, {0x0F, 0x40 | cc}, d, s, -1, pick(2) == 0);
        return "cmov" + std::to_string(cc) + regs;
    case 18:
        if (pick(2) == 0) {
            code.rr(0, {0x0F, 0x50}, d, xmm());
            return "movmskps r" + std::to_string(d);
        }
        code.rr(0, {0x0F, 0x90 | cc}, 0, 8 + pick(8));
        return "set" + std::to_string(cc);
    case 19:
        leave_if(code, cc);
        return "jcc" + std::to_string(cc);
    case 20: case 21: {
        const usize over = 1 + static_cast<usize>(pick(5));
        skips.push_back({code.skip(cc), index + 1 + over});
        return "jcc" + std::to_string(cc) + " over " + std::to_string(over);
    }
    case 22: {
        const int x = xmm();
        const bool wide = pick(2) == 0;
        if (pick(2) == 0) {
            code.rr(0xF3, {0x0F, 0x2C}, d, x, -1, false);
            return "cvttss2si r" + std::to_string(d) + ",xmm" + std::to_string(x);
        }
        if (pick(2) == 0) {
            code.rr(0xF3, {0x0F, 0x2A}, x, d, -1, false);
            return "cvtsi2ss xmm" + std::to_string(x) + ",r" + std::to_string(d);
        }
        // 66 is a mandatory prefix here and goes before REX.
        const bool to_gpr = pick(2) == 0;
        code.rr(0x66, {0x0F, to_gpr ? 0x7E : 0x6E}, x, d, -1, wide);
        return std::string(wide ? "movq" : "movd") + (to_gpr ? " to r" : " from r") +
               std::to_string(d) + " xmm" + std::to_string(x);
    }
    default: {
        const int x = xmm(), by = pick(18);
        const bool left = pick(2) == 0;
        code.rr(0x66, {0x0F, 0x73}, left ? 7 : 3, x, by);
        return std::string(left ? "pslldq" : "psrldq") + " xmm" + std::to_string(x) + "," +
               std::to_string(by);
    }
    }
}

TEST_F(IrX64SseBlocks, RandomBlocksMatchTheInterpreter) {
    m_ignore_flags = 0x10;   // AF is undefined after AND, OR, XOR and TEST
    int failures = 0;
    for (u32 round = 0; round < 3000 && failures < 3; ++round) {
        std::mt19937 rng(0x5EED0000u + round);
        Asm code;
        std::string listing = "seed " + std::to_string(round) + "\n";
        const u32 length = 3 + rng() % 22;
        std::vector<Skip> skips;
        std::vector<usize> starts;
        for (u32 i = 0; i < length; ++i) {
            starts.push_back(code.bytes.size());
            listing += "    " + add_random(code, rng, i, skips) + "\n";
        }
        starts.push_back(code.bytes.size());
        for (const Skip& skip : skips)
            code.land(skip.at, starts[std::min<usize>(skip.to, length)]);
        m_ignore_mxcsr = listing.find("cmpps") != std::string::npos ||
                         listing.find("cmpss") != std::string::npos
                             ? kSelfCompareDenormal : 0;
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr) << listing;
        for (int run = 0; run < 4; ++run) {
            CpuState s = start_state(run == 3 ? 0x9FC0 : 0x1F80);
            for (int x = 0; x < 16; ++x)
                set(s, x, singles(kSingles[rng() % kSingleCount], rng(),
                                  kSingles[rng() % kSingleCount], 0x3F000000u + (rng() >> 8)));
            s.flags.rflags = 0x202 | (rng() & 0x8D5);
            if (!matches(*block, s, [&] { return listing; })) {
                ++failures;
                break;
            }
        }
    }
}

}  // namespace
#endif
