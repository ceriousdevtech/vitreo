// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file test_ir_x64_self_loop.cpp
/// @brief Long-mode Tier 1: a block that branches back to its own start keeps
///        its XMM registers and its flag record in host registers from one
///        iteration to the next.
///
/// Everything that can look at the guest state must still find it: a fault in
/// the first iteration and in later ones, ahead of the loop's flag definitions
/// and behind them; a software raise; each way out; the return to the
/// dispatcher when the iteration budget is spent; a store into the loop's own
/// code. The interpreter is the oracle for RIP, all sixteen GPRs, all sixteen
/// XMM registers, RFLAGS and the data.

#if defined(__aarch64__)
#include "core/cpu/jit/ir/ir_passes.hpp"
#include "ir_x64_self_loop_fixture.hpp"

#include <cstdlib>
#include <random>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test::ir_x64_self_loop;

namespace {

const std::vector<Loop>& loops() {
    static const std::vector<Loop> all{
        {"load ; add ; sub ; jne", kLoad + kNext + kSub1, kJne},
        {"load ; add ; sub ecx ; jns", kLoad + kNext + Bytes{0x83, 0xE9, 0x01}, kJns},
        {"load ; sub ; jne", kLoad + kNextLea + kSub1, kJne},
        {"load ; add ; add -1 ; jne", kLoad + kNext + Bytes{0x48, 0x83, 0xC1, 0xFF}, kJne},
        {"load ; add ; add -1 ; jb", kLoad + kNext + Bytes{0x48, 0x83, 0xC1, 0xFF}, kJb},
        {"load ; add ; lea ; cmp ; jb", kLoad + kNext + kUp + kCmpRdx, kJb},
        {"load ; add ; lea ; cmp ; jbe", kLoad + kNext + kUp + kCmpRdx, kJbe},
        {"load ; add ; lea ; cmp ; jl", kLoad + kNext + kUp + kCmpRdx, kJl},
        {"load ; add ; lea ; cmp ecx, imm8 ; jne",
         kLoad + kNext + kDown + Bytes{0x83, 0xF9, 0x00}, kJne},
        {"load ; add ; lea ; test ; jne", kLoad + kNext + kDown + Bytes{0x48, 0x85, 0xC9}, kJne},
        {"load ; add ; lea ; cmp cl, imm8 ; jne",
         kLoad + kNext + kDown + Bytes{0x80, 0xF9, 0x00}, kJne},
        // The head writes the compared register: the compare stores it.
        {"lea ; load ; add ; cmp ; jb", kUp + kLoad + kNext + kCmpRdx, kJb},
        {"lea ; load ; add ; cmp ; jae",
         kUp + kLoad + kNext + Bytes{0x48, 0x39, 0xCA}, kJae},
        // An operand from memory is in no register at all.
        {"load ; add ; lea ; cmp rcx, [r9] ; jne",
         kLoad + kNext + kDown + Bytes{0x49, 0x3B, 0x09}, kJne},
        {"load ; add ; sub [r9], 1 ; jne",
         kLoad + kNext + Bytes{0x49, 0x83, 0x29, 0x01}, kJne},
        // A fault behind the definition, in front of the branch. The branch
        // does not find the flags of the SUB in the host's behind a load.
        {"add ; sub ; load ; jne", kNext + kSub1 + kLoad, kJne, false},
        {"load ; add ; sub ; store ; jne", kLoad + kNext + kSub1 + kStore, kJne},
        // One definition: the whole loop but its end is the head.
        {"load ; lea ; store ; sub ; jne", kLoad + kNextLea + kStore + kSub1, kJne},
        // INC and DEC keep CF: a fault behind one shows the CF the iteration
        // began with. The branch tells it (JB, JAE, TEST), or the last record
        // does.
        {"load ; inc ; store ; add ; cmp ; jb",
         kLoad + Bytes{0x48, 0xFF, 0xC1} + kStore + kNext + kCmpRdx, kJb},
        {"load ; inc ; store ; add ; cmp ; jl",
         kLoad + Bytes{0x48, 0xFF, 0xC1} + kStore + kNext + kCmpRdx, kJl},
        {"load ; inc ebx ; store ; add ; sub ; jne",
         kLoad + Bytes{0xFF, 0xC3} + kStore + kNext + kSub1, kJne},
        {"dec ; load ; add ; sub ; jne",
         Bytes{0x48, 0xFF, 0xCB} + kLoad + kNext + kSub1, kJne},
        {"dec ; load ; add ; sub ; jns",
         Bytes{0x48, 0xFF, 0xCB} + kLoad + kNext + kSub1, kJns},
        {"dec ; load ; add ; add -1 ; jne",
         Bytes{0x48, 0xFF, 0xCB} + kLoad + kNext + Bytes{0x48, 0x83, 0xC1, 0xFF}, kJne},
        {"dec ; load ; add ; lea ; test ; jne",
         Bytes{0xFF, 0xCB} + kLoad + kNext + kDown + Bytes{0x48, 0x85, 0xC9}, kJne},
        {"inc ; load ; add ; cmp ; jae",
         Bytes{0x48, 0xFF, 0xC1} + kLoad + kNext + Bytes{0x48, 0x39, 0xCA}, kJae},
        // R12-R15 have no host register of their own: the loop writes them
        // through, and that is all it stores.
        {"load ; add r12 ; xor r13 ; lea r15 ; add ; sub ; jne",
         kLoad + Bytes{0x49, 0x01, 0xC4, 0x4D, 0x31, 0xE5, 0x4F, 0x8D, 0x3C, 0x2E} + kNext +
             kSub1, kJne, false},
        // Shapes that keep the record in the loop.
        {"load ; inc ; inc ; store ; add ; sub ; jne",
         kLoad + Bytes{0x48, 0xFF, 0xC3, 0x48, 0xFF, 0xC2} + kStore + kNext + kSub1, kJne,
         false},
        {"load ; add ; add -1 ; jp", kLoad + kNext + Bytes{0x48, 0x83, 0xC1, 0xFF}, kJp, false},
        {"load ; add ; dec ; jne", kLoad + kNext + Bytes{0x48, 0xFF, 0xC9}, kJne, false},
        {"load ; lea ; dec ; jne", kLoad + kNextLea + Bytes{0x48, 0xFF, 0xC9}, kJne, false},
        {"load ; lea ; bt ; sub ; jne",
         kLoad + kNextLea + Bytes{0x48, 0x0F, 0xBA, 0xE1, 0x00} + kStore + kSub1, kJne, false},
        {"load ; setb ; add ; sub ; jne",
         kLoad + Bytes{0x0F, 0x92, 0xC3} + kNext + kSub1, kJne, false},
        {"load ; adc ; add ; sub ; jne",
         kLoad + Bytes{0x48, 0x83, 0xD3, 0x00} + kNext + kSub1, kJne, false},
        {"load ; shl rbx, cl ; store ; add ; sub ; jne",
         kLoad + Bytes{0x48, 0xD3, 0xE3} + kStore + kNext + kSub1, kJne, false},
    };
    return all;
}

// XMM0 is loaded, XMM1 sums, XMM2 and XMM4 are written from it, XMM3 is read
// only, XMM8 is written by the loop before anything reads it.
const Bytes kXmmLoad{0xF3, 0x41, 0x0F, 0x6F, 0x00};    // movdqu xmm0, [r8]
const Bytes kXmmAligned{0x41, 0x0F, 0x28, 0x00};       // movaps xmm0, [r8]
const Bytes kXmmStore{0xF3, 0x41, 0x0F, 0x7F, 0x09};   // movdqu [r9], xmm1
const Bytes kXmmWork = Bytes{0x66, 0x0F, 0xFE, 0xC8} + // paddd xmm1, xmm0
                       Bytes{0x66, 0x0F, 0x6F, 0xD1} + // movdqa xmm2, xmm1
                       Bytes{0x66, 0x0F, 0xEF, 0xD3} + // pxor xmm2, xmm3
                       Bytes{0x66, 0x44, 0x0F, 0x6F, 0xC2} +  // movdqa xmm8, xmm2
                       Bytes{0x66, 0x41, 0x0F, 0xFE, 0xE0};   // paddd xmm4, xmm8

const std::vector<Loop>& xmm_loops() {
    static const std::vector<Loop> all{
        {"xmm ; load first", kXmmLoad + kXmmWork + kNext + kSub1, kJne},
        {"xmm ; load last", kXmmWork + kNext + kXmmLoad + kSub1, kJne},
        {"xmm ; load behind the record", kXmmWork + kNext + kSub1 + kXmmLoad, kJne, false},
        {"xmm ; store", kXmmLoad + kXmmWork + kXmmStore + kNext + kSub1, kJne},
        {"xmm ; scalar load", kLoad + kXmmWork + kNext + kSub1, kJne},
        {"xmm ; movaps", kXmmAligned + kXmmWork + kNext + kSub1, kJne},
        {"xmm ; movaps, no other flags", kXmmAligned + kXmmWork + kNextLea + kSub1, kJne},
        {"xmm ; movaps behind the record", kXmmWork + kNext + kSub1 + kXmmAligned, kJne, false},
        {"xmm ; jp", kXmmLoad + kXmmWork + kNext + kSub1, kJp, false},
        {"xmm ; dec", kXmmLoad + kXmmWork + kNext + Bytes{0x48, 0xFF, 0xC9}, kJne, false},
    };
    return all;
}

// R8 starts N quadwords short of the end of the data: the access that walks
// with it faults in iteration N + 1. A count that runs out earlier leaves by
// the fall-through.
TEST_P(IrX64SelfLoop, FaultsAndExitsShowTheInterpretersState) {
    for (const std::vector<Loop>* set : {&loops(), &xmm_loops()}) {
        for (const Loop& loop : *set) {
            CompiledBlock* native = compile(with_branch(loop));
            ASSERT_NE(native, nullptr) << loop.what;
            for (const u64 before : {0u, 1u, 2u, 3u, 8u, 40u}) {
                for (const u64 count : {u64{1}, u64{2}, u64{5}, u64{0}, ~u64{0}, u64{0x80000003}}) {
                    for (const bool record : {false, true}) {
                        SCOPED_TRACE(testing::Message() << loop.what << ", " << before
                                     << " quadwords before the fault, count " << std::hex
                                     << count << (record ? ", lazy entry flags" : ""));
                        expect_matches(*native,
                                       seed(kData + kDataBytes - 8 * before, count, record), 3);
                        if (HasFailure()) return;
                    }
                }
            }
        }
    }
}

// A MOVAPS that walks by eight bytes is misaligned in every second iteration:
// #GP is raised in software, from the block's raise exit.
TEST_P(IrX64SelfLoop, ASoftwareRaiseShowsTheInterpretersState) {
    for (const Loop& loop : xmm_loops()) {
        CompiledBlock* native = compile(with_branch(loop));
        ASSERT_NE(native, nullptr) << loop.what;
        for (const u64 at : {0u, 8u, 16u, 24u}) {
            for (const bool record : {false, true}) {
                SCOPED_TRACE(testing::Message() << loop.what << " from +" << at);
                expect_matches(*native, seed(kData + at, 7, record), 3);
                if (HasFailure()) return;
            }
        }
    }
}

// `cmp rax, rbx ; je out` in the middle: that exit has its own flags, and the
// XMM registers of the iteration it is in.
TEST_P(IrX64SelfLoop, ASideExitLeavesWithItsIterationsState) {
    const Bytes cmp_rbx{0x48, 0x39, 0xD8};
    const Bytes je_out{0x74, 0x50};
    for (const Loop& loop : std::vector<Loop>{
             {"exit behind the head", kLoad + cmp_rbx + je_out + kNext + kSub1, kJne},
             {"exit in front of the head's fault",
              kNextLea + cmp_rbx + je_out + kLoad + kSub1, kJne},
             {"exit with xmm", kLoad + kXmmWork + cmp_rbx + je_out + kXmmLoad + kNext + kSub1, kJne},
             {"exit on the loop's own flags", kLoad + kNext + kSub1 + je_out, kJns}}) {
        CompiledBlock* native = compile(with_branch(loop));
        ASSERT_NE(native, nullptr) << loop.what;
        for (const u64 at : {0u, 1u, 2u, 6u}) {
            for (const bool record : {false, true}) {
                SCOPED_TRACE(testing::Message() << loop.what << " at " << at);
                CpuState start = seed(kData, 9, record);
                start.gpr.rbx = memory.read_u64(kData + 8 * at).value_or(0);
                expect_matches(*native, start, 3);
                if (HasFailure()) return;
            }
        }
    }
}

// A long loop comes back to the dispatcher at least every 65536 iterations, and
// that is where a suspended thread stops and GetThreadContext looks: all of the
// state is in CpuState there. A fault after that is as exact as before. SETB on
// the flags of the iteration before runs a counted cold piece in each one, and
// that counter asks for an early way out by changing the hop count.
TEST_P(IrX64SelfLoop, TheBudgetReturnsToTheDispatcherWithTheWholeState) {
    for (const std::vector<Loop>* set : {&loops(), &xmm_loops()}) {
        for (const Loop& loop : *set) {
            if (loop.cc != kJne) continue;
            // #GP in the second iteration: the walk is by eight bytes.
            if (std::string_view(loop.what).find("movaps") != std::string_view::npos) continue;
            SCOPED_TRACE(loop.what);
            CompiledBlock* native = compile(with_branch(loop));
            ASSERT_NE(native, nullptr);
            const CpuState start = seed(kData, ~u64{0} >> 1, true);
            CpuState state = start, oracle = start;
            ASSERT_TRUE(memory.write_u64(kOut, ~u64{0}).is_ok());
            (void)test::execute_like_dispatcher(*jit, *native, state);
            // This one counts to 256 only.
            const bool short_loop = std::string_view(loop.what).find("cmp cl") !=
                                    std::string_view::npos;
            EXPECT_EQ(state.pending_raise.active || state.rip != kCode, short_loop)
                << "RIP " << std::hex << state.rip << ", R8 " << state.gpr.r8 << ", RCX "
                << state.gpr.rcx;
            if (!short_loop) {
                ASSERT_TRUE(memory.write_u64(kOut, ~u64{0}).is_ok());
                oracle.materialize_lazy_flags();   // as every caller of the interpreter does
                Interpreter interpreter(oracle, memory);
                u32 steps = 0;
                do {
                    ASSERT_TRUE(stepped(interpreter));
                    ASSERT_LT(++steps, 2000000u) << "left where the interpreter never is";
                } while (oracle.rip != kCode || oracle.gpr.r8 != state.gpr.r8);
                EXPECT_GT(oracle.gpr.r8 - start.gpr.r8, 8u * 4096u);
                expect_same(state, oracle);
            }
            expect_matches(*native, start, ~u64{0});
            if (HasFailure()) return;
        }
    }
}

// The store that ends the walk writes the loop's own code: the thread leaves at
// an instruction boundary with the state the interpreter has there.
TEST_P(IrX64SelfLoop, AStoreIntoTheLoopLeavesWithTheWholeState) {
    const Loop loop{"store walks into the code",
                    kXmmWork + Bytes{0x49, 0x89, 0x18} +               // mov [r8], rbx
                        Bytes{0x49, 0x83, 0xC0, 0xF8} + kSub1, kJne};  // add r8, -8
    const Bytes bytes = with_branch(loop);
    for (const u64 before : {0u, 1u, 2u, 5u}) {
        SCOPED_TRACE(testing::Message() << before << " quadwords in front of the code");
        CompiledBlock* native = compile(bytes);
        ASSERT_NE(native, nullptr);
        ASSERT_LE(bytes.size(), 64u);
        memory.retain_jit_code_page(kCode, 1);   // as a cached block does: its first line
        // Behind the loop first, then its last bytes: R8 walks down onto them.
        CpuState start = seed(kCode + ((bytes.size() + 7) & ~usize{7}) - 8 + 8 * before, 9, true);
        start.gpr.rbx = 0x9090909090909090ull;
        CpuState state = start;
        (void)test::execute_like_dispatcher(*jit, *native, state);
        memory.release_jit_code_page(kCode);
        EXPECT_FALSE(state.pending_raise.active);
        EXPECT_NE(state.gpr.rcx, 0u) << "went on in code that is gone";
        SCOPED_TRACE(testing::Message() << "RIP " << std::hex << state.rip << ", R8 "
                                        << state.gpr.r8 << ", RCX " << state.gpr.rcx);
        // The oracle runs up to the same instruction of the same iteration.
        ASSERT_TRUE(memory.write_bytes(kCode, bytes.data(), bytes.size()));
        CpuState oracle = start;
        oracle.materialize_lazy_flags();   // as every caller of the interpreter does
        Interpreter interpreter(oracle, memory);
        u32 steps = 0;
        while ((oracle.rip != state.rip || oracle.gpr.rcx != state.gpr.rcx ||
                oracle.gpr.r8 != state.gpr.r8) && steps < 200) {
            ASSERT_TRUE(stepped(interpreter));
            ++steps;
        }
        ASSERT_LT(steps, 200u) << "left in a state the interpreter never has";
        expect_same(state, oracle);
        if (HasFailure()) return;
    }
}

/// A loop of random instructions around the walk and the count. RCX and R8 to
/// R9 and RSP are written by those two only.
struct RandomLoop {
    std::mt19937_64 rng;
    Bytes code;
    std::string text;
    u64 undefined{0};   ///< flags some instruction leaves undefined

    explicit RandomLoop(u64 seed) : rng(seed) {
        const u32 before = pick(5), between = pick(3), behind = pick(3);
        some(before);
        load_or_store();
        some(between);
        walk();
        some(behind);
        count();
        if (pick(6) == 0) some(1);
        const u8 cc = static_cast<u8>(pick(16));
        const i32 back = -static_cast<i32>(code.size() + 6);
        op({0x0F, static_cast<u8>(0x80 | cc)}, "jcc" + std::to_string(cc) + " start");
        put(back);
    }

private:
    static constexpr u8 kRegs[] = {0, 2, 3, 6, 7, 10, 11, 12, 13, 15};   // free ones
    u32 pick(u32 n) { return static_cast<u32>(rng() % n); }
    u8 reg() { return kRegs[pick(sizeof(kRegs))]; }
    void op(const Bytes& bytes, const std::string& what) {
        code.insert(code.end(), bytes.begin(), bytes.end());
        if (!what.empty()) text += (text.empty() ? "" : " ; ") + what;
    }
    void put(i32 v) {
        for (int i = 0; i < 4; ++i) code.push_back(static_cast<u8>(v >> (8 * i)));
    }
    static u8 rex(bool w, u8 r, u8 b) {
        return static_cast<u8>(0x40 | (w ? 8 : 0) | (r >= 8 ? 4 : 0) | (b >= 8 ? 1 : 0));
    }
    static u8 modrm(u8 mod, u8 r, u8 b) {
        return static_cast<u8>(mod << 6 | (r & 7) << 3 | (b & 7));
    }
    void some(u32 n) {
        while (n-- > 0) random_op();
    }
    void load_or_store() {
        const u8 r = reg();
        switch (pick(5)) {
        case 0: op({rex(true, r, 8), 0x8B, modrm(0, r, 8)}, "mov r" + std::to_string(r) + ", [r8]"); break;
        case 1: op({rex(false, r, 8), 0x8B, modrm(1, r, 8), 4}, "mov r" + std::to_string(r) + "d, [r8+4]"); break;
        case 2: op({0x41, 0x89, 0x00}, "mov [r8], eax"); break;
        case 3: op({0xF3, 0x41, 0x0F, 0x7E, 0x10}, "movq xmm2, [r8]"); break;
        default: op({0x49, 0x03, 0x18}, "add rbx, [r8]"); break;
        }
    }
    void walk() {
        if (pick(2) == 0) op(kNext, "add r8, 8");
        else op(kNextLea, "lea r8, [r8+8]");
    }
    void count() {
        switch (pick(8)) {
        case 0: op(kSub1, "sub rcx, 1"); break;
        case 1: op({0x83, 0xE9, 0x01}, "sub ecx, 1"); break;
        case 2: op(kUp + kCmpRdx, "lea rcx, [rcx+1] ; cmp rcx, rdx"); break;
        case 3: op(kDown + Bytes{0x48, 0x85, 0xC9}, "lea rcx, [rcx-1] ; test rcx, rcx"); break;
        case 4: op({0x48, 0x83, 0xC1, 0xFF}, "add rcx, -1"); break;
        case 5: op({0x48, 0xFF, 0xC9}, "dec rcx"); break;
        case 6: op(kDown + Bytes{0x80, 0xF9, 0x02}, "lea rcx, [rcx-1] ; cmp cl, 2"); break;
        default: op(kUp + Bytes{0x49, 0x3B, 0x09}, "lea rcx, [rcx+1] ; cmp rcx, [r9]"); break;
        }
    }
    void random_op() {
        const u8 d = reg(), s = reg();
        const bool w = pick(2) != 0;
        const std::string rd = "r" + std::to_string(d) + (w ? "" : "d"),
                          rs = "r" + std::to_string(s) + (w ? "" : "d");
        const u8 cc = static_cast<u8>(pick(16));
        switch (pick(18)) {
        case 0: case 1: case 2: {
            static constexpr struct { u8 op; const char* name; bool logic; } kAlu[] = {
                {0x01, "add ", false}, {0x29, "sub ", false}, {0x39, "cmp ", false},
                {0x21, "and ", true}, {0x31, "xor ", true}, {0x85, "test ", true},
                {0x11, "adc ", false}, {0x19, "sbb ", false}};
            const auto& a = kAlu[pick(8)];
            if (a.logic) undefined |= 0x10;
            op({rex(w, s, d), a.op, modrm(3, s, d)}, a.name + rd + ", " + rs);
            break;
        }
        case 3: op({rex(w, 0, d), 0xFF, modrm(3, 0, d)}, "inc " + rd); break;
        case 4: op({rex(w, 0, d), 0xFF, modrm(3, 1, d)}, "dec " + rd); break;
        case 5: op({rex(w, 0, d), 0x83, modrm(3, 7, d), static_cast<u8>(pick(256))}, "cmp " + rd + ", imm8"); break;
        case 6: op({rex(true, d, s), 0x8D, static_cast<u8>(modrm(1, d, s) | 0), static_cast<u8>((s & 7) == 4 ? 0x24 : 5),
                    static_cast<u8>(5)},
                   ""); code.resize(code.size() - ((s & 7) == 4 ? 0 : 1)); text += " ; lea " + rd + ", [" + rs + "+5]"; break;
        case 7: op({rex(false, 0, d), 0x0F, static_cast<u8>(0x90 | cc), modrm(3, 0, d)},
                   "set" + std::to_string(cc) + " " + rd + "b"); break;
        case 8: op({rex(w, d, s), 0x0F, static_cast<u8>(0x40 | cc), modrm(3, d, s)},
                   "cmov" + std::to_string(cc) + " " + rd + ", " + rs); break;
        case 9:
            undefined |= 0x810;
            op({rex(w, 0, d), 0xC1, modrm(3, 4, d), 3}, "shl " + rd + ", 3");
            break;
        case 10: op({0x49, 0x89, 0x01}, "mov [r9], rax"); break;
        case 11: op({0x41, 0x89, 0x59, 0x0C}, "mov [r9+12], ebx"); break;
        case 12: op({0x66, 0x0F, 0xFE, 0xCA}, "paddd xmm1, xmm2"); break;
        case 13: op({0x66, 0x44, 0x0F, 0xEF, 0xC9}, "pxor xmm9, xmm1"); break;
        case 14: op({0x66, 0x41, 0x0F, 0x6F, 0xD1}, "movdqa xmm2, xmm9"); break;
        case 15: op({0xF3, 0x41, 0x0F, 0x7F, 0x09}, "movdqu [r9], xmm1"); break;
        case 16:
            // Out of the loop to an address behind it.
            op({0x0F, static_cast<u8>(0x80 | cc)}, "jcc" + std::to_string(cc) + " out");
            put(0x800);
            break;
        default: load_or_store(); break;
        }
    }
};

// VITREO_TEST_SELF_LOOP_SEED and VITREO_TEST_SELF_LOOP_CASES for longer runs.
TEST_P(IrX64SelfLoop, RandomLoopsMatchTheInterpreter) {
    const auto number = [](const char* name, u64 otherwise) {
        const char* v = std::getenv(name);
        return v != nullptr ? std::strtoull(v, nullptr, 0) : otherwise;
    };
    const u64 first = number("VITREO_TEST_SELF_LOOP_SEED", 0x5E1F);
    const u64 cases = number("VITREO_TEST_SELF_LOOP_CASES", 300);
    Bytes data(0x400);
    ASSERT_TRUE(memory.read_bytes(kData + kDataBytes - data.size(), data.data(), data.size()));
    u64 refused = 0;
    for (u64 seed_value = first; seed_value < first + cases; ++seed_value) {
        const RandomLoop loop(seed_value);
        SCOPED_TRACE(testing::Message() << "seed 0x" << std::hex << seed_value << ": " << loop.text);
        CompiledBlock* native = compile(loop.code, true);
        if (HasFailure()) return;
        if (native == nullptr) {   // the tier leaves some forms to tier 0
            ++refused;
            continue;
        }
        defined_flags = ~loop.undefined;
        for (const u64 before : {0u, 1u, 7u, 40u}) {
            for (const u64 count : {u64{1}, u64{6}, ~u64{0} - 3}) {
                const CpuState start = seed(kData + kDataBytes - 8 * before, count, (count & 2) != 0);
                SCOPED_TRACE(testing::Message() << before << " quadwords before the end, count 0x"
                                                << std::hex << count);
                // The loops may write what they walk over.
                random_data = &data;
                expect_matches(*native, start, 3);
                random_data = nullptr;
                if (HasFailure()) return;
            }
        }
    }
    EXPECT_LT(refused * 2, cases) << "the tier refuses too many of these loops";
    RecordProperty("refused", std::to_string(refused));
    std::printf("%llu of %llu loops refused\n", refused, cases);
}

// What this is for: no store into CpuState inside the loop.
TEST_P(IrX64SelfLoop, NothingIsStoredToCpuStateInsideTheLoop) {
    if (!GetParam()) GTEST_SKIP() << "the region cache keeps no XMM homes over an access";
    if (!ir::pass_enabled(ir::Pass::LoopRecord) || !ir::pass_enabled(ir::Pass::RecordRecipe))
        GTEST_SKIP() << "passes off";
    for (const std::vector<Loop>* set : {&loops(), &xmm_loops()}) {
        for (const Loop& loop : *set) {
            CompiledBlock* native = compile(with_branch(loop));
            ASSERT_NE(native, nullptr) << loop.what;
            const std::vector<u32> words = loop_words(*native);
            if (!loop.record_leaves) continue;
            ASSERT_FALSE(words.empty()) << loop.what << ": no branch back";
            // An operand no register keeps is one store.
            const bool stored = std::string_view(loop.what).starts_with("lea") ||
                                std::string_view(loop.what).ends_with("cmp ; jl") ||
                                std::string_view(loop.what).find("[r9]") != std::string_view::npos;
            EXPECT_LE(state_stores(words), stored ? 1u : 0u) << loop.what;
        }
    }
}

INSTANTIATE_TEST_SUITE_P(MemoryModel, IrX64SelfLoop, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? std::string("Linear")
                                               : std::string("RegionCache");
                         });

}  // namespace
#endif  // defined(__aarch64__)
