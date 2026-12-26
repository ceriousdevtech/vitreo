// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_joins.cpp
/// @brief Branches that stay in their block: forward to a later instruction
///        (Op::Join) and back to the block's start, against the interpreter.
///
/// The two edges into a join disagree on everything the emitter knows but the
/// architectural state: which definition of the flags came last, which guest
/// registers and XMMs have their newest value only in a host register, and
/// what host NZCV holds.

#if defined(__aarch64__)
#include "ir_x64_sse_fixture.hpp"

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_sse;

namespace {

class IrX64Joins : public IrX64SseTest {
protected:
    /// Every case runs with the branch conditions on both sides.
    void expect_block(const Asm& code, const std::string& name) {
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr) << name;
        for (const u64 rcx : {0ull, 1ull, 5ull, 0x80000000ull, ~0ull}) {
            for (const u64 rdx : {0ull, 1ull, 0x7FFFFFFFull, ~0ull}) {
                for (const u64 rflags : {0x202ull, 0xAD7ull}) {
                    CpuState s = start_state();
                    s.gpr.set64(1, rcx);
                    s.gpr.set64(2, rdx);
                    s.flags.rflags = rflags;
                    if (!matches(*block, s, [&] { return name; })) return;
                }
            }
        }
    }
};

constexpr int kCmp = 0x39, kAdd = 0x01, kMov = 0x89, kXor = 0x31;

TEST_F(IrX64Joins, EveryConditionSkipsAndTheFlagsAreReadAfterwards) {
    for (int cc = 0; cc < 16; ++cc) {
        for (int read = 0; read < 16; ++read) {
            Asm code;
            code.rr(0, {kCmp}, 2, 1);                       // cmp ecx, edx
            const usize over = code.skip(cc);
            code.rr(0, {kAdd}, 6, 7);                       // add edi, esi
            code.land(over);
            code.rr(0, {0x0F, 0x90 | read}, 0, 9);          // setcc r9b
            code.rr(0, {0x0F, 0x40 | read}, 8, 7, -1, true); // cmovcc r8, rdi
            expect_block(code, "jcc " + std::to_string(cc) + " read " +
                                   std::to_string(read));
        }
    }
}

TEST_F(IrX64Joins, FlagsAfterAJoin) {
    struct Case { const char* name; std::vector<u8> skipped, after; };
    const std::vector<Case> cases{
        {"nothing between writes them", {0x89, 0xCE}, {0x0F, 0x92, 0xC1}},      // mov; setb cl
        {"inc merges CF", {0x01, 0xF7}, {0xFF, 0xC6, 0x0F, 0x92, 0xC1}},        // add; inc esi, setb
        {"adc reads CF", {0x29, 0xF7}, {0x11, 0xD6}},                           // sub; adc esi,edx
        {"redefined at once", {0x01, 0xF7}, {0x01, 0xD6, 0x0F, 0x98, 0xC1}},    // add; add, sets cl
        {"redefined behind a load", {0x01, 0xF7},
         {0x8B, 0x78, 0x08, 0x01, 0xD6}},                                       // mov edi,[rax+8]; add
        {"inc on one side only", {0xFF, 0xC7}, {0x0F, 0x46, 0xF2}},             // inc; cmovbe esi,edx
        {"shift by cl keeps them for a zero count", {0x01, 0xF7},
         {0xD3, 0xE6, 0x0F, 0x92, 0xC2}},                                       // shl esi,cl; setb dl
        {"live out", {0x01, 0xF7}, {0x89, 0xD6}},                               // add; mov
    };
    m_ignore_flags = 0x810;   // OF and AF of a shift by CL
    for (const Case& c : cases) {
        for (const int cc : {2, 4, 0xC, 0xF}) {
            Asm code;
            code.rr(0, {kCmp}, 2, 1);
            const usize over = code.skip(cc);
            code.bytes.insert(code.bytes.end(), c.skipped.begin(), c.skipped.end());
            code.land(over);
            code.bytes.insert(code.bytes.end(), c.after.begin(), c.after.end());
            expect_block(code, std::string(c.name) + ", jcc " + std::to_string(cc));
        }
    }
}

// Sixteen registers: some live in host registers and some in CpuState, and one
// edge wrote them.
TEST_F(IrX64Joins, RegistersWrittenOnOneEdge) {
    for (int reg = 0; reg < 16; ++reg) {
        if (reg == 4) continue;
        for (const bool wide : {false, true}) {
            Asm code;
            code.rr(0, {kAdd}, 6, reg, -1, wide);           // add reg, rsi
            code.rr(0, {kCmp}, 2, 1);
            const usize over = code.skip(0x5);
            code.rr(0, {kAdd}, 7, reg, -1, wide);           // add reg, rdi
            code.rr(0, {kXor}, reg, 5, -1, wide);           // xor rbp, reg
            code.land(over);
            code.rr(0, {kAdd}, reg, 6, -1, true);           // add rsi, reg
            expect_block(code, "r" + std::to_string(reg));
        }
    }
}

TEST_F(IrX64Joins, VectorRegistersWrittenOnOneEdge) {
    for (const int reg : {0, 3, 14, 15}) {
        for (const bool before : {false, true}) {
            for (const bool fault : {false, true}) {
                Asm code;
                if (before) code.rr(0, {0x0F, 0x58}, reg, 5);        // addps reg, xmm5
                code.rr(0, {kCmp}, 2, 1);
                const usize over = code.skip(0x5);
                code.rr(0, {0x0F, 0x59}, reg, 6);                    // mulps reg, xmm6
                code.rr(0, {0x0F, 0x58}, 7, reg);                    // addps xmm7, reg
                code.land(over);
                if (fault) code.mem(0, {0x8B}, 6, 3, 0);             // mov esi, [rbx]
                code.rr(0, {0x0F, 0x5C}, 7, reg);                    // subps xmm7, reg
                code.mem(0, {0x0F, 0x29}, reg, 0, 0x40);             // movaps [rax+40h], reg
                expect_block(code, "xmm" + std::to_string(reg) +
                                       (before ? " dirty before" : "") +
                                       (fault ? ", then a fault" : ""));
            }
        }
    }
}

TEST_F(IrX64Joins, SeveralBranches) {
    {
        Asm code;                                           // to one join
        code.rr(0, {0x85}, 1, 1);                           // test ecx, ecx
        const usize a = code.skip(0x4);
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {kCmp}, 2, 1);
        const usize b = code.skip(0x7);
        code.rr(0, {0x0F, 0x59}, 4, 3);
        code.rr(0, {kAdd}, 6, 13);
        code.land(a).land(b);
        code.rr(0, {0x0F, 0x58}, 4, 3);
        code.rr(0, {0x0F, 0x96}, 0, 9);
        expect_block(code, "one join");
    }
    {
        Asm code;                                           // nested, and crossing
        code.rr(0, {0x85}, 1, 1);
        const usize outer = code.skip(0x4);
        code.rr(0, {kCmp}, 2, 1);
        const usize inner = code.skip(0x2);
        code.rr(0, {kAdd}, 6, 12);
        code.land(inner);
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {kCmp}, 6, 2);
        const usize crossing = code.skip(0xF);
        code.rr(0, {kMov}, 12, 15);
        code.land(outer);
        code.rr(0, {0x0F, 0x59}, 6, 3);
        code.land(crossing);
        code.rr(0, {0x0F, 0x9F}, 0, 9);
        code.rr(0, {kXor}, 15, 7);
        expect_block(code, "nested and crossing");
    }
    {
        Asm code;                                           // a join at the terminal branch
        code.rr(0, {0x85}, 1, 1);
        const usize over = code.skip(0x5);
        code.rr(0, {kCmp}, 2, 1);
        code.land(over);
        const usize last = code.skip(0x2);
        code.land(last, 0x800);
        expect_block(code, "the terminal branch is a join");
    }
    {
        Asm code;                                           // COMISS decides, and its flags survive
        code.rr(0, {0x0F, 0x2F}, 3, 5);
        const usize over = code.skip(0x7);
        code.rr(0xF3, {0x0F, 0x10}, 3, 5);
        code.land(over);
        code.rr(0, {0x0F, 0x93}, 0, 9);
        expect_block(code, "comiss");
    }
}

TEST_F(IrX64Joins, BranchesBack) {
    {
        Asm code;                                           // to the start, from the middle
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {0xFF}, 1, 1);                           // dec ecx
        const usize again = code.skip(0xF);
        code.land(again, 0);
        code.rr(0, {0x0F, 0x59}, 3, 6);
        code.rr(0, {kAdd}, 2, 6);
        expect_block(code, "to the start");
    }
    {
        Asm code;                                           // ... with a skip inside the loop
        code.raw({0xF6, 0xC1, 0x01});                       // test cl, 1
        const usize over = code.skip(0x4);
        code.rr(0, {0x0F, 0x58}, 3, 5);
        code.rr(0, {kAdd}, 6, 14);
        code.land(over);
        code.rr(0, {0xFF}, 1, 1);
        const usize again = code.skip(0xF);
        code.land(again, 0);
        code.rr(0, {0x0F, 0x59}, 3, 6);
        expect_block(code, "to the start, over a join");
    }
    {
        Asm code;                                           // into the middle: leaves the block
        code.rr(0, {kXor}, 6, 6);
        const usize top = code.bytes.size();
        code.rr(0, {kAdd}, 1, 6);
        code.rr(0, {0xFF}, 1, 2);                           // dec edx
        code.raw({0x83, 0xFE, 0x20});                       // cmp esi, 32
        const usize again = code.skip(0x2);
        code.land(again, top);
        code.rr(0, {0x0F, 0x58}, 3, 5);
        CompiledBlock* block = prepare(code.bytes);
        ASSERT_NE(block, nullptr);
        CpuState s = start_state();
        s.gpr.set64(1, 3);
        matches(*block, s, [] { return std::string("into the middle"); });
    }
}

}  // namespace
#endif
