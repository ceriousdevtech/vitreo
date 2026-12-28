// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// The stack window (core/memory/stack_window.hpp): one test at a block's entry
// in place of a page check at each stack access, taken back by whoever makes a
// page less than plain read-write.
//
// The expected values come from the contract:
//  - VirtualProtect, VirtualFree, PAGE_GUARD and MEM_WRITE_WATCH act on every
//    thread by the time the call that sets them returns, as a TLB shootdown
//    makes them on a processor (Intel SDM Vol. 3A, "Propagation of
//    Paging-Structure Changes to Multiple Processors").
//  - An access violation names the first inaccessible byte, read or write, and
//    the faulting instruction, which has committed nothing.
//  - Results are those of the interpreter, whatever happens to the window
//    while the block runs.

#include "jit_tier_run_fixture.hpp"

#include "core/cpu/jit/translation_image.hpp"
#include "core/memory/guard_page_traps.hpp"
#include "core/memory/guest_image_registry.hpp"
#include "core/memory/stack_window.hpp"
#include "core/cpu/jit/stack_window_plan.hpp"

#include <csignal>
#include <functional>
#include <random>
#include <utility>

#include <unistd.h>

using namespace vitreo;
using namespace vitreo::cpu;
using namespace vitreo::cpu::jit;
using namespace vitreo::cpu::jit::test;

namespace {

class JitStackWindowTest : public JitTierRunTest {
protected:
    void inspect(const CompiledBlock& block) override { expect_anchors_seen(hot_words(block)); }

    /// LDAPUR / STLUR of any width through X17.
    /// (A field access goes through X17 as well, behind a check of its own.)
    static usize window_accesses(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0x3F200C00u) == 0x19000000u && ((w >> 5) & 31u) == 17u;
        })) - field_accesses(words);
    }

    /// LDUR / STUR Q through X17.
    static usize vector_accesses(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0xFFA00C00u) == 0x3C800000u && ((w >> 5) & 31u) == 17u;
        }));
    }
    /// From the word that sets X17 up to each access through it nothing lies
    /// that a revoker takes for the end of its life: a thread stopped anywhere
    /// between them gets the poison in X17. Over the finished words, because
    /// some are rewritten after the emitter looked at them.
    static void expect_anchors_seen(const std::vector<u32>& words) {
        for (usize i = 0; i < words.size(); ++i) {
            const u32 w = words[i];
            const bool scalar = (w & 0x3F200C00u) == 0x19000000u;
            const bool vector = (w & 0xFFA00C00u) == 0x3C800000u;
            if ((!scalar && !vector) || ((w >> 5) & 31u) != 17u) continue;
            if (scalar && is_field_access(words, i)) continue;  // checks for itself
            for (usize j = i; j-- > 0;) {
                const u32 before = words[j];
                if ((before & 0xFFE0FFFFu) == (arm64::add_x(17, REG_LINEAR_BASE, 0))) break;
                if ((before & 0xBF8003FFu) == 0x91000231u) continue;  // ADD/SUB X17,X17,#imm
                if (!word_ends_anchor(before)) continue;
                ADD_FAILURE() << "word " << j << " (" << std::hex << before
                              << ") hides the live address used at word " << std::dec << i;
                return;
            }
        }
    }
    /// UBFX X8, Xn, #0, #4.
    static usize alignment_checks(const std::vector<u32>& words) {
        return static_cast<usize>(std::count_if(words.begin(), words.end(), [](u32 w) {
            return (w & 0xFFFFFC1Fu) == (arm64::ubfx_x(8, 0, 0, 4) & 0xFFFFFC1Fu);
        }));
    }
    StackWindow& window() { return m_jit->jit_context_for_test().stack_window; }
};

// push rbx; push rsi; sub rsp,0x28; mov [rsp+0x20],rax; mov rcx,[rsp+0x20];
// mov [rsp+8],ecx; movzx edx,byte [rsp+8]; add rsp,0x28; pop rsi; pop rbx
const Bytes& frame_code() {
    static const Bytes code{
        0x53, 0x56, 0x48, 0x83, 0xEC, 0x28,
        0x48, 0x89, 0x44, 0x24, 0x20,
        0x48, 0x8B, 0x4C, 0x24, 0x20,
        0x89, 0x4C, 0x24, 0x08,
        0x0F, 0xB6, 0x54, 0x24, 0x08,
        0x48, 0x83, 0xC4, 0x28, 0x5E, 0x5B};
    return code;
}

TEST_F(JitStackWindowTest, OneEntryTestAndNoPageChecks) {
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(frame_code());
        CompiledBlock* cb = block_at(frame_code(), kCode64);
        ASSERT_NE(cb, nullptr);
        if (tier == Tier::Ir) EXPECT_TRUE(m_jit->ir_emit_active());
        const std::vector<u32> words = hot_words(*cb);
        EXPECT_EQ(page_checks(words), 0u);
        EXPECT_EQ(window_accesses(words), 8u);
        EXPECT_FALSE(cb->requires_protection_lease);
        EXPECT_NE(cb->link_entry(), nullptr) << "a window block links like any other";

        CpuState cpu = seeded();
        const CpuState before = cpu;
        run(frame_code(), cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rsp, before.gpr.rsp);
        EXPECT_EQ(cpu.gpr.rbx, before.gpr.rbx);
        EXPECT_EQ(cpu.gpr.rsi, before.gpr.rsi);
        EXPECT_EQ(cpu.gpr.rcx, before.gpr.rax);
        EXPECT_EQ(cpu.gpr.rdx, before.gpr.rax & 0xFF);
        EXPECT_EQ(m_declined, 0u);
        EXPECT_LE(window().lo, kRsp - 0x38);
        EXPECT_GE(window().hi, kRsp);
        EXPECT_GE(window().lo, kStack);
        EXPECT_LE(window().hi, kStack + kStackSize);
    }
}

// A trace the optimizing tier takes in pieces (jit_mixed_tier.cpp): one entry
// test covers all of them, whichever way its inner branch goes.
TEST_F(JitStackWindowTest, OneEntryTestCoversEverySegmentOfATrace) {
    // mov [rsp+20h],rax; mov rcx,[rsp+20h]; add rcx,rax; test al,1; jne L;
    // mov [rsp+28h],rcx; fld1; fstp st0 (stencils only); push rax; pop rsi;
    // L: mov rdi,[rsp+20h]; add rdx,rdi; mov [rsp+30h],rdx
    const Bytes code{0x48, 0x89, 0x44, 0x24, 0x20, 0x48, 0x8B, 0x4C, 0x24, 0x20,
                     0x48, 0x01, 0xC1, 0xA8, 0x01, 0x75, 0x0B,
                     0x48, 0x89, 0x4C, 0x24, 0x28, 0xD9, 0xE8, 0xDD, 0xD8, 0x50, 0x5E,
                     0x48, 0x8B, 0x7C, 0x24, 0x20, 0x48, 0x01, 0xFA,
                     0x48, 0x89, 0x54, 0x24, 0x30};
    m_traces = true;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* cb = block_at(code, kCode64);
        ASSERT_NE(cb, nullptr);
        if (tier == Tier::Ir) EXPECT_GE(m_jit->mixed_segment_count(), 2u);
        const std::vector<u32> words = hot_words(*cb);
        EXPECT_EQ(page_checks(words), 0u);
        EXPECT_EQ(std::count(words.begin(), words.end(),
                             arm64::ldp_x_off(8, 3, REG_JIT_CTX, (JIT_CTX_OFF_STACK_WINDOW + 8) / 8)),
                  1);
        for (u64 rax : {u64{0x10}, u64{0x11}}) {
            CpuState cpu = seeded();
            cpu.gpr.rax = rax;
            CpuState want = cpu;
            Interpreter interp(want, *m_memory);
            while (want.rip != kCode64 + code.size()) {
                const ExecResult r = interp.step();
                ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
            }
            run(code, cpu);
            ASSERT_FALSE(cpu.pending_raise.active);
            for (u8 r = 0; r < 16; ++r) EXPECT_EQ(cpu.gpr.get64(r), want.gpr.get64(r)) << +r;
            EXPECT_EQ(m_memory->read_u64(kRsp + 0x30).value(), cpu.gpr.rdx);
        }
    }
}

// A function compiled into its caller's trace, and the code behind the CALL,
// run on the caller's stack: the caller's entry test covers them. Not where a
// branch reaches the code behind the CALL on another RSP.
TEST_F(JitStackWindowTest, OneEntryTestCoversAnInlinedCall) {
    struct Restore {
        bool linked = JitCompiler::jit_link_enabled();
        Restore() {
            JitCompiler::enable_jit_link();
            JitCompiler::set_inline_cont_in_cold_code_for_test(true);
        }
        ~Restore() {
            JitCompiler::set_inline_cont_in_cold_code_for_test(false);
            if (!linked) JitCompiler::disable_jit_link();
        }
    } restore;
    constexpr GuestAddr f = kCode64 + 0x200, out = kCode64 + 0x300;
    const auto branch = [](Bytes& code, u8 op, GuestAddr to) {
        const u32 d = static_cast<u32>(to - (kCode64 + code.size() + 5));
        code.push_back(op);
        for (u32 b = 0; b < 4; ++b) code.push_back(static_cast<u8>(d >> (8 * b)));
    };
    // f: push rbx; mov rbx,[rsp+30h]; add rbx,rax; mov rcx,rbx; pop rbx; ret
    const Bytes callee{0x53, 0x48, 0x8B, 0x5C, 0x24, 0x30, 0x48, 0x01, 0xC3,
                       0x48, 0x89, 0xD9, 0x5B, 0xC3};
    // push rsi; sub rsp,28h; mov [rsp+20h],rax; call f;
    // mov rdx,[rsp+20h]; add rsp,28h; pop rsi; jmp out
    Bytes plain{0x56, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0x44, 0x24, 0x20};
    branch(plain, 0xE8, f);
    const usize plain_call = plain.size();
    for (u8 b : {0x48, 0x8B, 0x54, 0x24, 0x20, 0x48, 0x83, 0xC4, 0x28, 0x5E}) plain.push_back(b);
    branch(plain, 0xE9, out);
    // push rsi; test al,1; jne back; push rdi; call f;
    // back: mov rdx,[rsp]; mov rcx,[rsp+8]; jmp out
    Bytes joined{0x56, 0xA8, 0x01, 0x75, 0x06, 0x57};
    branch(joined, 0xE8, f);
    const usize joined_call = joined.size();
    for (u8 b : {0x48, 0x8B, 0x14, 0x24, 0x48, 0x8B, 0x4C, 0x24, 0x08}) joined.push_back(b);
    branch(joined, 0xE9, out);

    m_traces = true;
    struct Case { const Bytes& code; usize call_end; long tests; };
    for (const Case& c : {Case{plain, plain_call, 1}, Case{joined, joined_call, 2}}) {
        for (Tier tier : kTiers) {
            SCOPED_TRACE(std::string(name_of(tier)) + (c.tests == 1 ? " plain" : " joined"));
            use_tier(tier);
            place(callee, f);
            BasicBlock* const target = m_cache->insert(decode_at(callee, f, f));
            CompiledBlock* const inner = m_jit->compile(*target);
            ASSERT_NE(inner, nullptr);
            m_jit->publish_compiled_block(*target, *inner);
            place(c.code);
            const u64 before = JitCompiler::inline_cont_registered_for_test();
            const Bytes own(c.code.begin(), c.code.begin() + static_cast<long>(c.call_end));
            CompiledBlock* const compiled = m_jit->compile(decode_at(own, kCode64, kCode64));
            ASSERT_NE(compiled, nullptr);
            ASSERT_EQ(JitCompiler::inline_cont_registered_for_test(), before + 2)
                << "f or the code behind its CALL is not in the trace";
            CompiledBlock outer = *compiled;
            const std::vector<u32> words = hot_words(outer);
            expect_anchors_seen(words);
            EXPECT_EQ(page_checks(words), 0u);
            EXPECT_EQ(std::count(words.begin(), words.end(),
                                 arm64::ldp_x_off(8, 3, REG_JIT_CTX,
                                                  (JIT_CTX_OFF_STACK_WINDOW + 8) / 8)),
                      c.tests);
            for (u64 rax : {u64{0x10}, u64{0x11}}) {
                CpuState cpu = seeded();
                cpu.gpr.rax = rax;
                CpuState want = cpu;
                Interpreter interp(want, *m_memory);
                ASSERT_NO_FATAL_FAILURE(interpret_to(interp, want, out));
                ASSERT_TRUE(m_memory->write_u64(kRsp - 0x10, 0x55));
                EXPECT_EQ(execute_like_dispatcher(*m_jit, outer, cpu), JitExecResult::Continue);
                ASSERT_FALSE(cpu.pending_raise.active);
                EXPECT_EQ(cpu.rip, out);
                for (u8 r = 0; r < 16; ++r) EXPECT_EQ(cpu.gpr.get64(r), want.gpr.get64(r)) << +r;
            }
        }
    }
}

// Where a skipped PUSH joins the path that ran it, RSP is one of two values:
// an access behind the join takes no anchor and no offset from either.
TEST_F(JitStackWindowTest, AJoinWithTwoStackPointers) {
    // mov [rsp+20h],rax; mov rcx,[rsp+20h]; test al,1; jne L; push rdx;
    // L: mov [rsp+10h],rcx; mov rsi,[rsp+20h]; mov rdi,[rsp+18h]
    const Bytes code{0x48, 0x89, 0x44, 0x24, 0x20, 0x48, 0x8B, 0x4C, 0x24, 0x20,
                     0xA8, 0x01, 0x75, 0x01, 0x52,
                     0x48, 0x89, 0x4C, 0x24, 0x10, 0x48, 0x8B, 0x74, 0x24, 0x20,
                     0x48, 0x8B, 0x7C, 0x24, 0x18};
    m_traces = true;
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* cb = block_at(code, kCode64);
        ASSERT_NE(cb, nullptr);
        EXPECT_EQ(window_accesses(hot_words(*cb)), 3u) << "the two moves and the push";
        for (u64 rax : {u64{0x10}, u64{0x11}}) {
            SCOPED_TRACE(rax);
            const auto fill = [&] {
                for (u64 at = 0; at < 0x40; at += 8)
                    ASSERT_TRUE(m_memory->write_u64(kRsp - 8 + at, 0x5500 + at));
            };
            const auto stack = [&] {
                std::vector<u8> bytes(0x40);
                EXPECT_TRUE(m_memory->read_bytes(kRsp - 8, bytes.data(), bytes.size()));
                return bytes;
            };
            CpuState cpu = seeded();
            cpu.gpr.rax = rax;
            CpuState want = cpu;
            fill();
            Interpreter interp(want, *m_memory);
            interpret_to(interp, want, kCode64 + code.size());
            const std::vector<u8> want_stack = stack();
            fill();
            run(code, cpu);
            ASSERT_FALSE(cpu.pending_raise.active);
            for (u8 r = 0; r < 16; ++r) EXPECT_EQ(cpu.gpr.get64(r), want.gpr.get64(r)) << +r;
            EXPECT_EQ(stack(), want_stack);
        }
    }
}

// Every place RSP can be relative to the ends of its stack and to pages of
// other protections: the access that leaves the plain memory raises at its own
// address and instruction, with everything before it done.
TEST_F(JitStackWindowTest, FaultsAreExactAtEveryEdge) {
    const auto protect = [&](GuestAddr at, usize size, MemoryProtection p) {
        ASSERT_TRUE(m_memory->protect_region(at, size, p));
    };
    // Guest pages inside the stack, each in a host page of its own mix.
    const GuestAddr none = kStack + 0x5000, read = kStack + 0x9000, guard = kStack + 0xD000;
    protect(none, 0x1000, MemoryProtection::None);
    protect(read, 0x1000, MemoryProtection::Read);
    protect(guard, 0x1000, MemoryProtection::None);
    u8 armed = 0;
    guard_page::arm_range(guard, 0x1000, guard, guard + 0x1000, &armed, 3);

    // mov r8,rax; mov [rsp-0x18],rax; mov rcx,[rsp+0x10]; mov [rsp+0x20],edx
    const Bytes code{0x49, 0x89, 0xC0, 0x48, 0x89, 0x44, 0x24, 0xE8,
                     0x48, 0x8B, 0x4C, 0x24, 0x10, 0x89, 0x54, 0x24, 0x20};
    struct Access { i32 at; bool write; u32 width; u64 rip; };
    const Access order[] = {{-0x18, true, 8, kCode64 + 3},
                            {0x10, false, 8, kCode64 + 8},
                            {0x20, true, 4, kCode64 + 13}};
    const auto allowed = [&](u64 a, bool write) {
        if (a < kStack || a >= kStack + kStackSize) return false;
        const u64 page = a & ~u64{0xFFF};
        if (page == none || page == guard) return false;
        return page != read || !write;
    };
    for (Tier tier : kTiers) {
        use_tier(tier);
        place(code);
        for (const GuestAddr edge : {GuestAddr{kStack}, none, none + 0x1000, read, read + 0x1000,
                                     guard, guard + 0x1000, GuestAddr{kStack + kStackSize}}) {
            for (i32 step = -0x40; step <= 0x40; step += 8) {
                const GuestAddr rsp = edge + step;
                SCOPED_TRACE(::testing::Message() << name_of(tier) << std::hex << " rsp " << rsp);
                std::optional<Access> fault;
                for (const Access& a : order) {
                    if (!allowed(rsp + a.at, a.write)) { fault = a; break; }
                }
                CpuState cpu = seeded(rsp);
                run(code, cpu);
                EXPECT_EQ(cpu.gpr.get64(8), cpu.gpr.rax);
                if (!fault) {
                    ASSERT_FALSE(cpu.pending_raise.active);
                    EXPECT_EQ(cpu.gpr.rcx, m_memory->read_u64(rsp + 0x10).value());
                    EXPECT_EQ(m_memory->read_u64(rsp - 0x18).value(), cpu.gpr.rax);
                    continue;
                }
                if (cpu.pending_raise.active) {
                    expect_raise(cpu, fault->write, rsp + fault->at, fault->rip);
                } else {
                    // The declined first instruction ran in the interpreter,
                    // which reports through its own context.
                    EXPECT_EQ(cpu.rip, fault->rip);
                }
            }
        }
    }
    guard_page::unregister_region(guard);
}

// What a prologue does with the callee-saved XMM registers: one page test, one
// alignment check, one word per access.
TEST_F(JitStackWindowTest, SixteenByteSavesAndRestores) {
    // sub rsp,58h; movaps [rsp+20h],xmm6; movaps [rsp+30h],xmm7;
    // movups [rsp+41h],xmm1; movaps xmm7,[rsp+20h]; movups xmm6,[rsp+3Ch];
    // paddd xmm7,[rsp+30h]; movdqa [rsp],xmm7; add rsp,58h
    const Bytes code{0x48, 0x83, 0xEC, 0x58, 0x0F, 0x29, 0x74, 0x24, 0x20,
                     0x0F, 0x29, 0x7C, 0x24, 0x30, 0x0F, 0x11, 0x4C, 0x24, 0x41,
                     0x0F, 0x28, 0x7C, 0x24, 0x20, 0x0F, 0x10, 0x74, 0x24, 0x3C,
                     0x66, 0x0F, 0xFE, 0x7C, 0x24, 0x30, 0x66, 0x0F, 0x7F, 0x3C, 0x24,
                     0x48, 0x83, 0xC4, 0x58};
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CompiledBlock* cb = block_at(code, kCode64);
        ASSERT_NE(cb, nullptr);
        if (tier == Tier::Ir) EXPECT_TRUE(m_jit->ir_emit_active());
        const std::vector<u32> words = hot_words(*cb);
        EXPECT_EQ(page_checks(words), 0u);
        EXPECT_EQ(vector_accesses(words), 7u);
        EXPECT_EQ(alignment_checks(words), 1u);

        // RSP as it is on entry to a function, and one that is 16-byte aligned
        // there, whose first MOVAPS raises #GP(0): an access violation with
        // no address (tools/oracle_probe/sse_align_probe.expected).
        CpuState cpu = seeded(kRsp + 8);
        CpuState want = cpu;
        {
            Interpreter interp(want, *m_memory);
            interpret_to(interp, want, kCode64 + code.size());
        }
        std::vector<u8> expected(0x60), got(0x60);
        ASSERT_TRUE(m_memory->read_bytes(kRsp - 0x58, expected.data(), expected.size()));
        const std::vector<u8> zero(0x60);
        ASSERT_TRUE(m_memory->write_bytes(kRsp - 0x58, zero.data(), zero.size()));
        run(code, cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        ASSERT_TRUE(m_memory->read_bytes(kRsp - 0x58, got.data(), got.size()));
        EXPECT_EQ(got, expected);
        for (u8 x = 0; x < 16; ++x) {
            EXPECT_EQ(cpu.sse.xmm[x].u64_[0], want.sse.xmm[x].u64_[0]) << +x;
            EXPECT_EQ(cpu.sse.xmm[x].u64_[1], want.sse.xmm[x].u64_[1]) << +x;
        }
        EXPECT_EQ(m_declined, 0u);
        cpu = seeded(kRsp);
        run(code, cpu);
        expect_raise(cpu, false, ~u64{0}, kCode64 + 4);
        EXPECT_EQ(cpu.gpr.rsp, kRsp - 0x58);
    }
}

// The alignment check of one path says nothing about the other: here the
// branch goes round the first MOVAPS.
TEST_F(JitStackWindowTest, AnAlignmentCheckCountsOnlyWhereItRan) {
    // test al,1; jne L; movaps [rsp+20h],xmm1; mov [rsp+8],rax;
    // L: movaps [rsp+30h],xmm2; mov rcx,[rsp+8]
    const Bytes code{0xA8, 0x01, 0x75, 0x0A, 0x0F, 0x29, 0x4C, 0x24, 0x20,
                     0x48, 0x89, 0x44, 0x24, 0x08,
                     0x0F, 0x29, 0x54, 0x24, 0x30, 0x48, 0x8B, 0x4C, 0x24, 0x08};
    m_traces = true;
    for (Tier tier : kTiers) {
        for (u64 rax : {u64{0x10}, u64{0x11}}) {
            for (u32 off : {0u, 8u}) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << " rax " << rax << " +" << off);
                use_tier(tier);
                place(code);
                CpuState cpu = seeded(kRsp + off);
                cpu.gpr.rax = rax;
                run(code, cpu);
                if (off == 0) {
                    EXPECT_FALSE(cpu.pending_raise.active);
                    EXPECT_EQ(cpu.rip, kCode64 + code.size());
                } else {
                    expect_raise(cpu, false, ~u64{0}, kCode64 + ((rax & 1) != 0 ? 14 : 4));
                }
            }
        }
    }
}

// Sixteen bytes that start anywhere around the end of what may be accessed:
// the first byte that may not is the fault's address, and a store that faults
// has written none of its bytes. The interpreter says the same.
TEST_F(JitStackWindowTest, SixteenByteFaultsAreExact) {
    const GuestAddr none = kStack + 0x5000, read = kStack + 0x9000;
    ASSERT_TRUE(m_memory->protect_region(none, 0x1000, MemoryProtection::None));
    ASSERT_TRUE(m_memory->protect_region(read, 0x1000, MemoryProtection::Read));
    // mov r8,rax; movups [rsp-20h],xmm2; movups xmm3,[rsp+18h]
    const Bytes code{0x49, 0x89, 0xC0, 0x0F, 0x11, 0x54, 0x24, 0xE0,
                     0x0F, 0x10, 0x5C, 0x24, 0x18};
    const auto peek = [&](GuestAddr at) {
        std::vector<int> bytes;
        for (u32 i = 0; i < 0x40; ++i) {
            u8 b = 0;
            bytes.push_back(m_memory->read_bytes(at + i, &b, 1) ? b : -1);
        }
        return bytes;
    };
    const auto fill = [&](GuestAddr at) {
        for (u32 i = 0; i < 0x40; ++i) {
            const u8 b = static_cast<u8>(0xA0 + i);
            (void)m_memory->write_bytes(at + i, &b, 1);
        }
    };
    for (Tier tier : kTiers) {
        use_tier(tier);
        place(code);
        for (const GuestAddr edge : {GuestAddr{kStack}, none, none + 0x1000, read, read + 0x1000,
                                     GuestAddr{kStack + kStackSize}}) {
            for (i32 step = -0x38; step <= 0x38; step += 4) {
                const GuestAddr rsp = edge + step;
                SCOPED_TRACE(::testing::Message() << name_of(tier) << std::hex << " rsp " << rsp);
                fill(rsp - 0x30);
                CpuState want = seeded(rsp);
                bool raises = false;
                u64 error = 0, address = 0;
                {
                    Interpreter interp(want, *m_memory);
                    while (!raises && want.rip != kCode64 + code.size()) {
                        raises = interp.step() == ExecResult::Exception;
                    }
                    error = interp.context().exception_error;
                    address = interp.context().exception_addr;
                }
                const std::vector<int> expected = peek(rsp - 0x30);
                fill(rsp - 0x30);
                CpuState cpu = seeded(rsp);
                run(code, cpu);
                EXPECT_EQ(peek(rsp - 0x30), expected);
                EXPECT_EQ(cpu.rip, want.rip);
                EXPECT_EQ(cpu.sse.xmm[3].u64_[0], want.sse.xmm[3].u64_[0]);
                EXPECT_EQ(cpu.sse.xmm[3].u64_[1], want.sse.xmm[3].u64_[1]);
                if (raises) expect_raise(cpu, error != 0, address, want.rip);
                else EXPECT_FALSE(cpu.pending_raise.active);
            }
        }
    }
}

// The revoker decides from the words ahead whether X17 is an address.
TEST(StackWindowPlanTest, WhatEndsAnAnchor) {
    EXPECT_FALSE(word_ends_anchor(arm64::ldr_q_uoff(17, REG_CPU_STATE, 4))) << "V17 is not X17";
    EXPECT_FALSE(word_ends_anchor(arm64::str_q_uoff(17, REG_CPU_STATE, 4)));
    EXPECT_FALSE(word_ends_anchor(0x3CC10231u)) << "ldur q17,[x17,#16]";
    EXPECT_FALSE(word_ends_anchor(0xD9400220u)) << "ldapur x0,[x17]";
    EXPECT_FALSE(word_ends_anchor(arm64::ldr_x_uoff(3, REG_JIT_CTX, 1)));
    EXPECT_FALSE(word_ends_anchor(0xD5033BBFu)) << "dmb ish";
    EXPECT_FALSE(word_ends_anchor(arm64::add_x_imm(9, 12, 8)));
    EXPECT_TRUE(word_ends_anchor(arm64::ldr_x_uoff(17, REG_CPU_STATE, 1)));
    EXPECT_TRUE(word_ends_anchor(arm64::ldp_x_off(3, 17, REG_JIT_CTX, 1)));
    EXPECT_TRUE(word_ends_anchor(arm64::add_x_imm(17, 12, 8)));
    EXPECT_TRUE(word_ends_anchor(0xF8BFC120u)) << "ldapr x0,[x9]: a fault may patch it";
    EXPECT_TRUE(word_ends_anchor(arm64::b_imm(8)));
    EXPECT_TRUE(word_ends_anchor(arm64::cbnz_x(8, 8)));
    EXPECT_TRUE(word_ends_anchor(0)) << "a branch not placed yet";
}

// RSP that is no multiple of 8, on, before and across 16-byte granules: the
// result is the interpreter's.
TEST_F(JitStackWindowTest, MisalignedStackPointer) {
    for (Tier tier : kTiers) {
        use_tier(tier);
        place(frame_code());
        for (u32 off = 0; off < 32; ++off) {
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " +" << off);
            CpuState want = seeded(kRsp + off);
            {
                Interpreter interp(want, *m_memory);
                while (want.rip != kCode64 + frame_code().size())
                    ASSERT_EQ(interp.step(), ExecResult::Continue);
            }
            const u64 slot = m_memory->read_u64(kRsp + off - 0x18).value();
            ASSERT_TRUE(m_memory->write_u64(kRsp + off - 0x18, 0));
            for (int again = 0; again < 40; ++again) {
                CpuState cpu = seeded(kRsp + off);
                run(frame_code(), cpu);
                ASSERT_FALSE(cpu.pending_raise.active);
                for (u8 r = 0; r < 16; ++r) EXPECT_EQ(cpu.gpr.get64(r), want.gpr.get64(r)) << +r;
                EXPECT_EQ(m_memory->read_u64(kRsp + off - 0x18).value(), slot);
            }
        }
    }
}

// A block and the page it stands on: MEM_WRITE_WATCH records its stack stores,
// and code on the stack is invalidated by them.
TEST_F(JitStackWindowTest, WatchedPagesAndCodePagesAreNotInTheWindow) {
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(frame_code());
        CpuState cpu = seeded();
        run(frame_code(), cpu);
        ASSERT_LT(window().lo, window().hi);

        std::array<u8, kStackSize / 0x1000 / 8 + 1> dirty{}, armed{};
        write_watch::register_region(kStack, kStackSize, dirty.data(), armed.data(), false);
        m_memory->linear_watch_range_retain(kStack, kStackSize);
        EXPECT_GE(window().lo, window().hi) << "arming the watch revokes the window";
        cpu = seeded();
        run(frame_code(), cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_TRUE(write_watch::test_bit(dirty.data(), (kRsp - 0x18 - kStack) >> 12));
        m_memory->linear_watch_range_release(kStack, kStackSize);
        write_watch::unregister_region(kStack);

        // The stack page with RSP on it holds a block.
        cpu = seeded();
        run(frame_code(), cpu);
        const Bytes tiny{0x48, 0x89, 0xC2, 0x48, 0x89, 0xC2};
        ASSERT_TRUE(m_memory->write_bytes(kRsp - 0x800, tiny.data(), tiny.size()));
        BasicBlock on_stack = decode_at(tiny, kRsp - 0x800, kRsp - 0x800);
        ASSERT_NE(m_jit->compile(on_stack), nullptr);
        const u64 page = (kRsp - 0x800) & ~u64{0xFFF};
        m_memory->retain_jit_code_page(page);
        EXPECT_TRUE(window().hi <= page || window().lo >= page + 0x1000 ||
                    window().lo >= window().hi);
        cpu = seeded();
        run(frame_code(), cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_TRUE(window().hi <= page || window().lo >= page + 0x1000 ||
                    window().lo >= window().hi);
        m_memory->release_jit_code_page(page);
    }
}

// A part of a trace that makes an entry test of its own can refuse while the
// test at the trace's start passes. The refusals count against the trace: it is
// recompiled without a window, and does not leave at that part for ever.
TEST_F(JitStackWindowTest, APartThatKeepsRefusingRecompilesTheTrace) {
    struct Settings {
        bool linked = JitCompiler::jit_link_enabled();
        Settings() {
            JitCompiler::enable_jit_link();
            JitCompiler::set_inline_cont_in_cold_code_for_test(true);
            JitCompiler::set_cold_residency_for_test(1);
        }
        ~Settings() {
            JitCompiler::set_cold_residency_for_test(-1);
            JitCompiler::set_inline_cont_in_cold_code_for_test(false);
            if (!linked) JitCompiler::disable_jit_link();
        }
    } settings;
    ScopedCompileMemoIsolation memo;
    constexpr GuestAddr f = kCode64 + 0x200, out = kCode64 + 0x300;
    const auto branch = [](Bytes& code, u8 op, GuestAddr to) {
        const u32 d = static_cast<u32>(to - (kCode64 + code.size() + 5));
        code.push_back(op);
        for (u32 b = 0; b < 4; ++b) code.push_back(static_cast<u8>(d >> (8 * b)));
    };
    // f: push rbx; mov rbx,[rsp+30h]; pop rbx; ret
    const Bytes callee{0x53, 0x48, 0x8B, 0x5C, 0x24, 0x30, 0x5B, 0xC3};
    // push rsi; test al,1; jne back; push rdi; call f;
    // back: mov rdx,[rsp+200h]; mov rcx,[rsp+208h]; jmp out
    // Two stack pointers reach `back`, so it tests for itself.
    Bytes code{0x56, 0xA8, 0x01, 0x75, 0x06, 0x57};
    branch(code, 0xE8, f);
    const GuestAddr back = kCode64 + code.size();
    const Bytes own = code;
    for (u8 b : {0x48, 0x8B, 0x94, 0x24, 0x00, 0x02, 0x00, 0x00,
                 0x48, 0x8B, 0x8C, 0x24, 0x08, 0x02, 0x00, 0x00}) code.push_back(b);
    branch(code, 0xE9, out);
    // Only what `back` reads is on the next host page, which holds a block.
    constexpr GuestAddr rsp = kRsp - 0x180;
    static_assert((kRsp & 0x3FFF) == 0);
    constexpr u64 a = 0x1122334455667788ull, b = 0x8877665544332211ull;

    m_traces = true;
    for (const char* inlined : {"1", "0"}) {
        ScopedEnvironmentFlag callee_inline{"VITREO_JIT_CALLEE_INLINE", inlined};
        for (Tier tier : kTiers) {
            SCOPED_TRACE(std::string(name_of(tier)) + " callee inlined: " + inlined);
            use_tier(tier);
            m_jit->reset_cold_residency_for_test();
            place(callee, f);
            BasicBlock* const target = m_cache->insert(decode_at(callee, f, f));
            CompiledBlock* const inner = m_jit->compile(*target);
            ASSERT_NE(inner, nullptr);
            m_jit->publish_compiled_block(*target, *inner);
            place(code);
            const u64 parts = JitCompiler::inline_cont_registered_for_test();
            BasicBlock* const cached = m_cache->insert(decode_at(own, kCode64, kCode64));
            CompiledBlock* const compiled = m_jit->compile(*cached);
            ASSERT_NE(compiled, nullptr);
            ASSERT_GT(JitCompiler::inline_cont_registered_for_test(), parts);
            CompiledBlock trace = *compiled;
            m_jit->publish_compiled_block(*cached, *compiled);

            const auto enter = [&](CompiledBlock& block, u64 rax, CpuState& cpu) {
                cpu = seeded(rsp);
                cpu.gpr.rax = rax;
                const u64 at = rsp - (rax == 1 ? 8 : 16) + 0x200;
                EXPECT_TRUE(m_memory->write_u64(at, a) && m_memory->write_u64(at + 8, b));
                return execute_like_dispatcher(*m_jit, block, cpu);
            };
            CpuState cpu;
            m_memory->retain_jit_code_page(kRsp);
            const auto before = JitCompiler::cold_residency_stats();
            for (u32 k = 0; k < JitCompiler::kStackProofDeoptThreshold; ++k) {
                ASSERT_EQ(enter(trace, k & 1, cpu), JitExecResult::Unsupported) << k;
                ASSERT_EQ(cpu.rip, back);
                ASSERT_EQ(cpu.gpr.rsp, rsp - ((k & 1) != 0 ? 8 : 16));
                ASSERT_FALSE(cpu.pending_raise.active);
            }
            m_jit->service_cold_residency();
            const auto after = JitCompiler::cold_residency_stats();
            EXPECT_EQ(after.proof_drops - before.proof_drops, 1u);
            EXPECT_EQ(after.withdrawals - before.withdrawals, 1u);
            EXPECT_EQ(cached->compiled_code, nullptr) << "the trace is still in use";

            CompiledBlock* const again = m_jit->compile(decode_at(own, kCode64, kCode64));
            ASSERT_NE(again, nullptr);
            CompiledBlock variant = *again;
            for (const u64 rax : {u64{0}, u64{1}}) {
                EXPECT_EQ(enter(variant, rax, cpu), JitExecResult::Continue);
                EXPECT_FALSE(cpu.pending_raise.active);
                EXPECT_EQ(cpu.rip, out);
                EXPECT_EQ(cpu.gpr.rdx, a);
                EXPECT_EQ(cpu.gpr.rcx, b);
            }
            m_memory->release_jit_code_page(kRsp);
            m_jit->reset_cold_residency_for_test();
        }
    }
}

// So long a block that the entry test's TBNZ does not reach the cold side after
// its end. It still compiles, with a B there, and its test passes and refuses
// as any other's.
TEST_F(JitStackWindowTest, AVeryLongBlock) {
    Bytes code;
    for (u32 i = 0; i < 185; ++i) {
        for (u8 b : {0xF0, 0x48, 0x0F, 0xC1, 0x57, 0x40}) code.push_back(b);  // lock xadd [rdi+40h],rdx
    }
    // mov rcx,[rsp+8]; mov rax,[rsp+10h]
    for (u8 b : {0x48, 0x8B, 0x4C, 0x24, 0x08, 0x48, 0x8B, 0x44, 0x24, 0x10}) code.push_back(b);
    constexpr u64 a = 0x1122334455667788ull, b = 0x8877665544332211ull;
    ASSERT_TRUE(m_memory->write_u64(kRsp + 8, a) && m_memory->write_u64(kRsp + 16, b));
    use_tier(Tier::Stencil);
    place(code);
    CompiledBlock* const block = block_at(code, kCode64);
    ASSERT_NE(block, nullptr);
    const std::vector<u32> words = hot_words(*block);
    ASSERT_GT(words.size(), 1u << 13) << "not long enough to say anything";
    EXPECT_EQ(window_accesses(words), 2u);
    EXPECT_EQ(std::count(words.begin(), words.end(), arm64::tbz(8, 63, 8)), 1) << "over a B";
    for (const bool refused : {false, true}) {
        SCOPED_TRACE(refused ? "refused" : "taken");
        if (refused) m_memory->retain_jit_code_page(kRsp);
        CpuState cpu = seeded();
        cpu.gpr.rdi = kData64 + 0x800;
        run(code, cpu);
        ASSERT_FALSE(cpu.pending_raise.active);
        EXPECT_EQ(cpu.gpr.rcx, a);
        EXPECT_EQ(cpu.gpr.rax, b);
        EXPECT_EQ(m_declined != 0, refused);
        if (refused) m_memory->release_jit_code_page(kRsp);
    }
}

// L: inc rax; mov [rsp+0x20],rax; mov rcx,[rsp+0x20]; dec rdx; jnz L
// The loop never leaves translated code. When the call that takes the page's
// write access returns, no store completes any more, and the loop raises at
// the store.
// A block that declines its entry hands its first instruction to the
// interpreter with an earlier block's flag record still pending. The record is
// settled first (guest_run_loop.cpp), or the CF of an interpreted SHL is hidden
// under the one INC left alone.
TEST_F(JitStackWindowTest, ADeclinedBlockGoesOnWithSettledFlags) {
    // stc/clc; inc r8d; jmp +0;  shl qword [rsp+40],3; mov rcx,[rsp+40]; jmp +0;
    // adc rax,0
    Bytes code{0xF9, 0x41, 0xFF, 0xC0, 0xEB, 0x00,
               0x48, 0xC1, 0x64, 0x24, 0x28, 0x03, 0x48, 0x8B, 0x4C, 0x24, 0x28, 0xEB, 0x00,
               0x48, 0x83, 0xD0, 0x00};
    for (Tier tier : kTiers) {
        for (const bool carry_in : {false, true}) {
            for (const bool carry_out : {false, true}) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << " CF " << carry_in
                                                  << " then " << carry_out);
                use_tier(tier);
                code[0] = carry_in ? 0xF9 : 0xF8;
                place(code);
                const u64 slot = carry_out ? 0x2000000000000001ull : 0x1ull;
                ASSERT_TRUE(m_memory->write_u64(kRsp + 40, slot));
                CpuState want = seeded();
                Interpreter interp(want, *m_memory);
                interpret_to(interp, want, kCode64 + code.size());
                ASSERT_TRUE(m_memory->write_u64(kRsp + 40, slot));
                // A page that holds a block is in no window.
                m_memory->retain_jit_code_page(kRsp);
                CpuState cpu = seeded();
                run(code, cpu);
                ASSERT_FALSE(cpu.pending_raise.active);
                EXPECT_GT(m_declined, 0u);
                EXPECT_EQ(cpu.gpr.rax, want.gpr.rax);
                EXPECT_EQ(cpu.gpr.rcx, slot << 3);
                EXPECT_EQ(cpu.gpr.rax - seeded().gpr.rax, carry_out ? 1u : 0u);
                m_memory->release_jit_code_page(kRsp);
            }
        }
    }
}

TEST_F(JitStackWindowTest, ProtectionTakenFromARunningLoop) {
    const Bytes code{0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24, 0x20,
                     0x48, 0x8B, 0x4C, 0x24, 0x20, 0x48, 0xFF, 0xCA, 0x75, 0xEE};
    for (Tier tier : kTiers) {
        // The whole host page (the hardware enforces it) and one guest page of
        // it (only the revocation does).
        for (usize size : {usize{0x4000}, usize{0x1000}}) {
            for (MemoryProtection taken : {MemoryProtection::Read, MemoryProtection::None}) {
                SCOPED_TRACE(::testing::Message() << name_of(tier) << " size " << size);
                use_tier(tier);
                place(code);
                const GuestAddr page = kRsp;
                auto* const slot = reinterpret_cast<std::atomic<u64>*>(
                    m_memory->linear_base() + kRsp + 0x20);
                for (int round = 0; round < 60; ++round) {
                    ASSERT_TRUE(m_memory->write_u64(kRsp + 0x20, 0));
                    std::atomic<bool> raised{false};
                    CpuState cpu = seeded();
                    cpu.gpr.rax = 0;
                    cpu.gpr.rdx = ~u64{0};
                    std::thread runner([&] {
                        run(code, cpu, 1u << 30);
                        raised.store(true, std::memory_order_release);
                    });
                    while (slot->load(std::memory_order_relaxed) < 1000 + 37u * round) {}
                    ASSERT_TRUE(m_memory->protect_region(page, size, taken));
                    // (A no-access page is read through a host page that stays
                    // readable only in the mixed case.)
                    const bool visible = taken == MemoryProtection::Read || size != 0x4000;
                    const u64 at_return = visible ? slot->load(std::memory_order_seq_cst) : 0;
                    runner.join();
                    ASSERT_TRUE(raised.load());
                    if (visible) {
                        EXPECT_EQ(slot->load(), at_return)
                            << "a store completed after VirtualProtect had returned";
                    }
                    const bool at_load = cpu.rip == kCode64 + 8;
                    if (taken == MemoryProtection::None && at_load) {
                        expect_raise(cpu, false, kRsp + 0x20, kCode64 + 8);
                    } else {
                        expect_raise(cpu, true, kRsp + 0x20, kCode64 + 3);
                        if (visible) EXPECT_EQ(cpu.gpr.rax, at_return + 1);
                    }
                    ASSERT_TRUE(m_memory->protect_region(page, size, MemoryProtection::ReadWrite));
                }
            }
        }
    }
}

// Several stores in a run share one address register. Wherever in the run the
// page is taken away, the stores before that point are done, the one that
// raises and those after it are not -- with a load of XMM1's own register,
// which has X17's number, in the middle.
TEST_F(JitStackWindowTest, ProtectionTakenBetweenStoresOfOneRun) {
    // L: inc rax; mov [rsp+20h],rax; movaps xmm1,xmm2; mov [rsp+28h],rax;
    // movaps [rsp+30h],xmm1; mov [rsp+40h],rax; dec rdx; jnz L
    const Bytes code{0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24, 0x20, 0x0F, 0x28, 0xCA,
                     0x48, 0x89, 0x44, 0x24, 0x28, 0x0F, 0x29, 0x4C, 0x24, 0x30,
                     0x48, 0x89, 0x44, 0x24, 0x40, 0x48, 0xFF, 0xCA, 0x75, 0xE1};
    struct Store { u32 at; u64 rip; };
    const Store stores[] = {{0x20, 3}, {0x28, 11}, {0x40, 21}};
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        const auto slot = [&](u32 at) {
            return reinterpret_cast<std::atomic<u64>*>(m_memory->linear_base() + kRsp + at);
        };
        std::map<u64, u32> raised_at;
        for (u32 round = 0; round < 300; ++round) {
            for (const Store& s : stores) ASSERT_TRUE(m_memory->write_u64(kRsp + s.at, 0));
            CpuState cpu = seeded();
            cpu.gpr.rax = 0;
            cpu.gpr.rdx = ~u64{0};
            std::thread runner([&] { run(code, cpu, 1u << 30); });
            while (slot(0x40)->load(std::memory_order_relaxed) < 500 + 13u * round) {}
            ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::Read));
            u64 at_return[3];
            for (u32 i = 0; i < 3; ++i) at_return[i] = slot(stores[i].at)->load();
            runner.join();
            const u64 rip = cpu.rip - kCode64;
            ++raised_at[rip];
            ASSERT_TRUE(rip == 3 || rip == 11 || rip == 16 || rip == 21) << rip;
            const u32 at = rip == 3 ? 0x20 : rip == 11 ? 0x28 : rip == 16 ? 0x30 : 0x40;
            expect_raise(cpu, true, kRsp + at, kCode64 + rip);
            for (u32 i = 0; i < 3; ++i) {
                const u64 now = slot(stores[i].at)->load();
                EXPECT_EQ(now, at_return[i]) << "a store completed after VirtualProtect had returned";
                EXPECT_EQ(now, cpu.gpr.rax - (stores[i].rip < rip ? 0 : 1)) << std::hex << stores[i].at;
            }
            ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::ReadWrite));
            if (HasFailure()) return;
        }
        for (const auto& [rip, count] : raised_at)
            std::printf("  %s: %u of 300 at +%llu\n", name_of(tier), count,
                        static_cast<unsigned long long>(rip));
    }
}

// The same promise with other code between a thread and its next store: words
// that were rewritten after emission, stubs that save X14 and put it back, cold
// arms, and an RSP far from where the block began.
TEST_F(JitStackWindowTest, ProtectionTakenWhileOtherCodeRuns) {
    // Four guest pages of one host page that disagree: every load goes the
    // way of a mixed page.
    constexpr GuestAddr kMixed = kData64 + 0x380000;
    ASSERT_TRUE(m_memory->map_region(kMixed, 0x4000, MemoryProtection::ReadWrite));
    ASSERT_TRUE(m_memory->protect_region(kMixed + 0x1000, 0x1000, MemoryProtection::None));
    struct Body { const char* name; Bytes code; };
    const Body bodies[] = {
        // inc rax; movaps xmm0,[rsp+30h]; mov [rsp+20h],rax;
        // movaps xmm0,[rsp+40h]; mov [rsp+28h],rax; dec rdx; jnz
        {"dead vector load", {0x48, 0xFF, 0xC0, 0x0F, 0x28, 0x44, 0x24, 0x30, 0x48, 0x89, 0x44,
                              0x24, 0x20, 0x0F, 0x28, 0x44, 0x24, 0x40, 0x48, 0x89, 0x44, 0x24,
                              0x28, 0x48, 0xFF, 0xCA, 0x75, 0xE4}},
        // adc rcx,0; mov [rsp+28h],rcx; mov [rsp+20h],rax; lea rax,[rax+1];
        // shl rsi,1; jmp
        {"carry of a shift", {0x48, 0x83, 0xD1, 0x00, 0x48, 0x89, 0x4C, 0x24, 0x28, 0x48, 0x89,
                              0x44, 0x24, 0x20, 0x48, 0x8D, 0x40, 0x01, 0x48, 0xD1, 0xE6, 0xEB,
                              0xE9}},
        // mov rsi,[rbx]; inc rax; mov [rsp+20h],rax; mov [rsp+28h],rax; dec rdx; jnz
        {"load from a mixed page", {0x48, 0x8B, 0x33, 0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24,
                                    0x20, 0x48, 0x89, 0x44, 0x24, 0x28, 0x48, 0xFF, 0xCA, 0x75,
                                    0xEB}},
        // movups xmm0,[rbx]; the rest as above
        {"16 bytes from a mixed page", {0x0F, 0x10, 0x03, 0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44,
                                        0x24, 0x20, 0x48, 0x89, 0x44, 0x24, 0x28, 0x48, 0xFF,
                                        0xCA, 0x75, 0xEB}},
        // inc rax; mov [rsp+20h],rax; sub rsp,12000h; mov [rsp+12028h],rax;
        // add rsp,12000h; dec rdx; jnz
        {"a large frame", {0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24, 0x20, 0x48, 0x81, 0xEC,
                           0x00, 0x20, 0x01, 0x00, 0x48, 0x89, 0x84, 0x24, 0x28, 0x20, 0x01,
                           0x00, 0x48, 0x81, 0xC4, 0x00, 0x20, 0x01, 0x00, 0x48, 0xFF, 0xCA,
                           0x75, 0xDD}},
    };
    auto* const slot = reinterpret_cast<std::atomic<u64>*>(m_memory->linear_base() + kRsp + 0x20);
    for (Tier tier : kTiers) {
        for (const Body& body : bodies) {
            SCOPED_TRACE(::testing::Message() << name_of(tier) << ": " << body.name);
            use_tier(tier);
            place(body.code);
            for (u32 round = 0; round < 200; ++round) {
                ASSERT_TRUE(m_memory->write_u64(kRsp + 0x20, 0));
                CpuState cpu = seeded();
                cpu.gpr.rax = 0;
                cpu.gpr.rbx = kMixed + 0x800;
                cpu.gpr.rdx = ~u64{0};
                std::thread runner([&] { run(body.code, cpu, 1u << 30); });
                while (slot->load(std::memory_order_relaxed) < 200 + 7u * round) {}
                ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::Read));
                std::vector<u8> at_return(0x1000), after(0x1000);
                std::memcpy(at_return.data(), m_memory->linear_base() + kRsp, at_return.size());
                runner.join();
                std::memcpy(after.data(), m_memory->linear_base() + kRsp, after.size());
                EXPECT_EQ(after, at_return) << "a store completed after VirtualProtect had returned";
                ASSERT_TRUE(cpu.pending_raise.active);
                EXPECT_EQ(cpu.pending_raise.args[0], 1u);
                EXPECT_TRUE(cpu.pending_raise.args[1] == kRsp + 0x20 ||
                            cpu.pending_raise.args[1] == kRsp + 0x28)
                    << std::hex << cpu.pending_raise.args[1];
                ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::ReadWrite));
                if (HasFailure()) return;
            }
        }
    }
}

// A thread that moves between two stacks, so that a range is a spare of its
// window at one moment and in use at the next, while each is taken in turn.
TEST_F(JitStackWindowTest, ProtectionTakenWhileStacksAreSwitched) {
    const GuestAddr stacks[] = {kRsp, kOther + 0x8000};
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(frame_code());
        std::atomic<bool> stop{false};
        std::atomic<u64> frames{0};
        std::thread runner([&] {
            for (u64 i = 1; !stop.load(std::memory_order_relaxed); ++i) {
                CpuState cpu = seeded(stacks[i & 1]);
                cpu.gpr.rax = i;
                run(frame_code(), cpu);
                frames.store(i, std::memory_order_relaxed);
            }
        });
        while (frames.load() < 100) {}
        std::vector<u8> at_return(0x1000), after(0x1000);
        for (u32 round = 0; round < 4000 && !HasFailure(); ++round) {
            const GuestAddr page = (stacks[round & 1] - 0x18) & ~u64{0xFFF};
            ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::Read));
            std::memcpy(at_return.data(), m_memory->linear_base() + page, at_return.size());
            const u64 from = frames.load();
            while (frames.load(std::memory_order_relaxed) < from + 3) {}
            std::memcpy(after.data(), m_memory->linear_base() + page, after.size());
            EXPECT_EQ(after, at_return) << "a store completed after VirtualProtect had returned";
            ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::ReadWrite));
        }
        stop.store(true);
        runner.join();
    }
}

// Every backward branch of a loop that moves RSP needs a new proof: these run
// off the end of their window into a read-only page.
TEST_F(JitStackWindowTest, LoopsThatPush) {
    const GuestAddr page = kRsp - 0x6000;
    ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::Read));
    struct Loop { const char* name; Bytes code; u64 rcx; };
    const Loop loops[] = {
        // push rax; push rdx; <branch>
        {"loop", {0x50, 0x52, 0xE2, 0xFC}, 5000},
        {"jrcxz", {0x50, 0x52, 0xE3, 0xFC}, 0},
        {"jmp", {0x50, 0x52, 0xEB, 0xFC}, 0},
        // push rax; push rdx; dec rcx; jnz
        {"jnz", {0x50, 0x52, 0x48, 0xFF, 0xC9, 0x75, 0xF9}, 5000},
    };
    for (Tier tier : kTiers) {
        for (const Loop& loop : loops) {
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " " << loop.name);
            use_tier(tier);
            place(loop.code);
            CpuState cpu = seeded();
            cpu.gpr.rcx = loop.rcx;
            run(loop.code, cpu);
            expect_raise(cpu, true, page + 0xFF8, kCode64);
            EXPECT_EQ(cpu.gpr.rsp, page + 0x1000);
        }
    }
    ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::ReadWrite));
}

/// A signed translation image over [base, base + 0x4000), written to a
/// temporary file and loaded; gone, both of them, at the end of the test.
class SignedImage {
public:
    using Code = std::vector<std::pair<GuestAddr, Bytes>>;
    ~SignedImage() {
        timage::reset_for_test();
        ::unlink(m_path);
    }
    void load(GuestMemory& memory, GuestAddr base, u64 image_id, const Code& code,
              const std::function<BasicBlock(const Bytes&, GuestAddr)>& decode) {
        constexpr u8 key[16]{};
        for (const auto& [at, bytes] : code) {
            ASSERT_TRUE(memory.write_bytes(at, bytes.data(), bytes.size()));
        }
        ASSERT_TRUE(memory.protect_region(base, 0x4000, MemoryProtection::ReadExecute));
        memory.images().register_image(GuestImageIdentity{base, base + 0x4000, image_id, base});
        const int fd = ::mkstemp(m_path);
        ASSERT_GE(fd, 0);
        ::close(fd);
        timage::reset_for_test();
        JitCompiler builder(memory);
        std::vector<JitCompiler::ImageBlockInput> blocks;
        for (const auto& [at, bytes] : code) {
            auto& input = blocks.emplace_back();
            input.addr = at;
            input.guest_bytes = bytes;
            ASSERT_TRUE(builder.compile_for_image(decode(bytes, at), input.emission))
                << builder.m_image_decline;
        }
        timage::TableHeader header{};
        header.is_64bit = 1;
        header.image_base = base;
        header.image_size = 0x4000;
        header.image_id = image_id;
        builder.image_identity(true, header.cfg_hash, header.pin_layout, header.ir_policy,
                               header.flags);
        std::vector<u8> payload, tables;
        ASSERT_TRUE(JitCompiler::build_image_payload(blocks, header, payload, tables));
        std::string error;
        ASSERT_TRUE(timage::write_image(m_path, payload, tables, key, error)) << error;
        ASSERT_NE(timage::load_image(m_path, key, error), nullptr) << error;
    }

private:
    char m_path[40]{"/tmp/vitreo-window-image.XXXXXX"};
};

// CALL and RET between the blocks of an image, on the linear address space a
// 64-bit process has: the RET comes back to the instruction behind the CALL
// without leaving the image, and only while [RSP] still names it (Intel SDM
// Vol. 2B, RET: the target is the qword popped).
TEST_F(JitStackWindowTest, CallsInsideASignedImageReturnThroughTheStack) {
    const bool linked = JitCompiler::jit_link_enabled();
    JitCompiler::enable_jit_link();
    const GuestAddr caller = kCode64, back = caller + 5, f = kCode64 + 0x200;
    const GuestAddr caller2 = kCode64 + 0x400, g = kCode64 + 0x600, other = kCode64 + 0x800;
    const GuestAddr out = kCode64 + 0x5000;
    const auto rel = [](u8 op, GuestAddr at, GuestAddr to) {
        const u32 d = static_cast<u32>(to - (at + 5));
        return Bytes{op, static_cast<u8>(d), static_cast<u8>(d >> 8),
                     static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
    };
    const auto then = [](Bytes a, const Bytes& b) {
        a.insert(a.end(), b.begin(), b.end());
        return a;
    };
    const u32 o = static_cast<u32>(other - (caller2 + 5));
    SignedImage image;
    ASSERT_NO_FATAL_FAILURE(image.load(
        *m_memory, kCode64, 0x57AD,
        {{caller, rel(0xE8, caller, f)},
         {back, then({0x48, 0x89, 0xC2}, rel(0xE9, back + 3, out))},          // mov rdx,rax
         {f, {0x53, 0xB8, 0x2A, 0x00, 0x00, 0x00, 0x5B, 0xC3}},               // push rbx ; mov eax,42 ; pop rbx ; ret
         {caller2, rel(0xE8, caller2, g)},
         {caller2 + 5, then({0x48, 0x89, 0xC2}, rel(0xE9, caller2 + 8, out))},
         {g, {0x48, 0x81, 0x04, 0x24, static_cast<u8>(o), static_cast<u8>(o >> 8),
              static_cast<u8>(o >> 16), static_cast<u8>(o >> 24), 0xC3}},     // add [rsp],other - back ; ret
         {other, then({0xB9, 0x07, 0x00, 0x00, 0x00}, rel(0xE9, other + 5, out))}},
        [&](const Bytes& code, GuestAddr at) { return decode_at(code, at, at); }));

    m_jit = std::make_unique<JitCompiler>(*m_memory);
    m_jit->set_block_cache(m_cache.get());
    // An image's memory helpers are looked up in the mode of the block compiled
    // last.
    ASSERT_NE(m_jit->compile(decode_at({0x50, 0xC3}, kCode64 + 0x3F00, kCode64 + 0x3F00)), nullptr);
    const auto run = [&](GuestAddr at) {
        CpuState cpu = seeded();
        cpu.rip = at;
        cpu.gpr.rsp = kRsp;
        cpu.gpr.rcx = cpu.gpr.rdx = 0;
        BasicBlock* block = m_cache->lookup(at);
        if (block == nullptr) {
            BasicBlock adopted;
            CompiledBlock* const code = m_jit->adopt_from_image(at, true, adopted);
            EXPECT_NE(code, nullptr);
            if (code == nullptr) return cpu;
            block = m_cache->insert(std::move(adopted));
            m_jit->publish_adopted_block(*block, *code);
        }
        CompiledBlock entry = compiled_from_cache(*block);
        EXPECT_EQ(execute_like_dispatcher(*m_jit, entry, cpu), JitExecResult::Continue);
        return cpu;
    };
    for (u32 round = 0; round < 3; ++round) {
        SCOPED_TRACE(round);
        CpuState cpu = run(caller);
        EXPECT_EQ(cpu.rip, out) << "the RET left the image";
        EXPECT_EQ(cpu.gpr.rdx, 42u);
        EXPECT_EQ(cpu.gpr.rsp, kRsp);
        EXPECT_EQ(m_memory->read_u64(kRsp - 8).value_or(0), back);
        cpu = run(caller2);
        EXPECT_EQ(cpu.rip, other) << "the RET went to the pushed address, not to [RSP]";
        EXPECT_EQ(cpu.gpr.rdx, 0u);
        EXPECT_EQ(cpu.gpr.rsp, kRsp);
    }
    if (!linked) JitCompiler::disable_jit_link();
}

// A block of an image that only another block's link leads to: the dispatcher has
// never seen it, and a stack access that crosses 16 bytes has to leave it at the
// very instruction all the same.
TEST_F(JitStackWindowTest, MisalignedStackPointerBehindAnImageLink) {
    const bool linked = JitCompiler::jit_link_enabled();
    JitCompiler::enable_jit_link();
    const GuestAddr entry = kCode64, f = kCode64 + 0x200, out = kCode64 + 0x5000;
    const auto jump = [](GuestAddr at, GuestAddr to) {
        const u32 d = static_cast<u32>(to - (at + 5));
        return Bytes{0xE9, static_cast<u8>(d), static_cast<u8>(d >> 8),
                     static_cast<u8>(d >> 16), static_cast<u8>(d >> 24)};
    };
    Bytes body{0x48, 0xFF, 0xC0,                // inc rax
               0x48, 0x89, 0x44, 0x24, 0x20,    // mov [rsp+20h],rax
               0x48, 0xFF, 0xC3,                // inc rbx
               0x48, 0x8B, 0x4C, 0x24, 0x20,    // mov rcx,[rsp+20h]
               0x4C, 0x8B, 0x44, 0x24, 0x28};   // mov r8,[rsp+28h]
    const Bytes leave = jump(f + body.size(), out);
    body.insert(body.end(), leave.begin(), leave.end());
    SignedImage image;
    ASSERT_NO_FATAL_FAILURE(image.load(
        *m_memory, kCode64, 0x57AE, {{entry, jump(entry, f)}, {f, body}},
        [&](const Bytes& code, GuestAddr at) { return decode_at(code, at, at); }));
    m_jit = std::make_unique<JitCompiler>(*m_memory);
    m_jit->set_block_cache(m_cache.get());
    ASSERT_NE(m_jit->compile(decode_at({0x50, 0xC3}, kCode64 + 0x3F00, kCode64 + 0x3F00)), nullptr);
    BasicBlock adopted;
    CompiledBlock* const code = m_jit->adopt_from_image(entry, true, adopted);
    ASSERT_NE(code, nullptr);
    BasicBlock* const block = m_cache->insert(std::move(adopted));
    m_jit->publish_adopted_block(*block, *code);

    // Every word of the block that was not adopted names an instruction of it
    // or none, and the stack accesses name theirs.
    const timage::LoadedImage* const loaded = timage::image_for(f, true);
    ASSERT_NE(loaded, nullptr);
    const timage::BlockEntry* const e = loaded->find(f);
    ASSERT_NE(e, nullptr);
    ASSERT_NE(e->rip_map_offset, 0u);
    const u8* const at = loaded->map->code() + e->code_offset;
    std::vector<GuestAddr> accesses;
    for (u32 i = 0; i < e->code_size; i += 4) {
        JitFaultMetadata md{};
        ASSERT_TRUE(jit_fault_metadata_for_pc(reinterpret_cast<uintptr_t>(at + i), md));
        EXPECT_EQ(md.block_rip, f);
        u32 word = 0;
        std::memcpy(&word, at + i, sizeof word);
        if (window_accesses({word}) == 0) continue;
        ASSERT_TRUE(md.has_guest_rip);
        accesses.push_back(md.guest_rip);
    }
    EXPECT_EQ(accesses, (std::vector<GuestAddr>{f + 3, f + 11, f + 16}));

    for (u32 off = 0; off < 32; ++off) {
        SCOPED_TRACE(off);
        ASSERT_TRUE(m_memory->write_u64(kRsp + off + 0x20, 0));
        ASSERT_TRUE(m_memory->write_u64(kRsp + off + 0x28, 0x1122334455667788));
        CpuState cpu = seeded(kRsp + off);
        cpu.rip = entry;
        const u64 rax = cpu.gpr.rax, rbx = cpu.gpr.rbx;
        CompiledBlock start = compiled_from_cache(*block);
        // Where the access crosses 16 bytes, the block is left at it and the
        // interpreter goes on from there.
        for (int step = 0; step < 8 && cpu.rip != out; ++step) {
            if (cpu.rip == entry) {
                ASSERT_EQ(execute_like_dispatcher(*m_jit, start, cpu), JitExecResult::Continue);
            } else {
                Interpreter interp(cpu, *m_memory);
                const ExecResult stepped = interp.step();
                ASSERT_TRUE(stepped == ExecResult::Continue || stepped == ExecResult::Branch);
            }
            ASSERT_FALSE(cpu.pending_raise.active) << std::hex << cpu.rip;
        }
        EXPECT_EQ(cpu.rip, out);
        EXPECT_EQ(cpu.gpr.rax, rax + 1);
        EXPECT_EQ(cpu.gpr.rbx, rbx + 1);
        EXPECT_EQ(cpu.gpr.rcx, rax + 1);
        EXPECT_EQ(cpu.gpr.r8, 0x1122334455667788u);
        EXPECT_EQ(cpu.gpr.rsp, kRsp + off);
    }
    if (!linked) JitCompiler::disable_jit_link();
}

// The loop as a signed translation image, whose code lies outside the arena and
// cannot be patched: it is stopped like any other.
TEST_F(JitStackWindowTest, ProtectionTakenFromASignedImage) {
    const Bytes code{0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24, 0x20,
                     0x48, 0x8B, 0x4C, 0x24, 0x20, 0x48, 0xFF, 0xCA, 0x75, 0xEE};
    SignedImage signed_image;
    ASSERT_NO_FATAL_FAILURE(signed_image.load(
        *m_memory, kCode64, 0x57AC, {{kCode64, code}},
        [&](const Bytes& bytes, GuestAddr at) { return decode_at(bytes, at, at); }));
    const BasicBlock block = decode_at(code, kCode64, kCode64);

    m_jit = std::make_unique<JitCompiler>(*m_memory);
    m_jit->set_block_cache(m_cache.get());
    ASSERT_NE(m_jit->compile(block), nullptr);  // publishes the helpers
    BasicBlock adopted;
    CompiledBlock* const image = m_jit->adopt_from_image(kCode64, true, adopted);
    ASSERT_NE(image, nullptr);
    const std::vector<u32> words = hot_words(*image);
    EXPECT_EQ(page_checks(words), 0u);
    EXPECT_EQ(window_accesses(words), 2u);
    auto* const slot =
        reinterpret_cast<std::atomic<u64>*>(m_memory->linear_base() + kRsp + 0x20);
    for (u32 round = 0; round < 40; ++round) {
        ASSERT_TRUE(m_memory->write_u64(kRsp + 0x20, 0));
        CpuState cpu = seeded();
        cpu.gpr.rax = 0;
        cpu.gpr.rdx = ~u64{0};
        std::thread runner([&] {
            for (u32 budget = 1u << 30; budget != 0 && !cpu.pending_raise.active; --budget) {
                if (execute_like_dispatcher(*m_jit, *image, cpu) == JitExecResult::Unsupported ||
                    cpu.rip != kCode64) {
                    break;
                }
            }
        });
        while (slot->load(std::memory_order_relaxed) < 1000 + 37u * round) {}
        ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::Read));
        const u64 at_return = slot->load(std::memory_order_seq_cst);
        runner.join();
        EXPECT_EQ(slot->load(), at_return)
            << "a store completed after VirtualProtect had returned";
        // Out of the block: at the store, or at the entry before the INC.
        if (cpu.rip == kCode64) {
            EXPECT_EQ(cpu.gpr.rax, at_return);
        } else {
            EXPECT_TRUE(cpu.rip == kCode64 + 3 || cpu.rip == kCode64 + 8) << std::hex << cpu.rip;
        }
        ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::ReadWrite));
        if (HasFailure()) return;
    }
}

// The same loop, stopped inside a signal handler, whose return puts the old
// registers back: the change of protection has to wait for that. On the
// thread's own stack and on an alternate signal stack.
std::atomic<int> g_handler_state{0};  // 1: inside, 2: may leave

TEST_F(JitStackWindowTest, RevokedWhileInASignalHandler) {
    const Bytes code{0x48, 0xFF, 0xC0, 0x48, 0x89, 0x44, 0x24, 0x20,
                     0x48, 0x8B, 0x4C, 0x24, 0x20, 0x48, 0xFF, 0xCA, 0x75, 0xEE};
    struct sigaction before {};
    std::vector<u8> signal_stack(256 * 1024);
    for (bool own_stack : {true, false}) {
        SCOPED_TRACE(own_stack ? "the thread's stack" : "an alternate stack");
        struct sigaction action {};
        action.sa_handler = [](int) {
            g_handler_state.store(1);
            while (g_handler_state.load() != 2) {}
        };
        action.sa_flags = own_stack ? 0 : SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        ASSERT_EQ(sigaction(SIGUSR2, &action, own_stack ? &before : nullptr), 0);
        for (int round = 0; round < 8; ++round) {
            use_tier(Tier::Ir);
            place(code);
            ASSERT_TRUE(m_memory->write_u64(kRsp + 0x20, 0));
            auto* const slot = reinterpret_cast<std::atomic<u64>*>(
                m_memory->linear_base() + kRsp + 0x20);
            CpuState cpu = seeded();
            cpu.gpr.rax = 0;
            cpu.gpr.rdx = ~u64{0};
            g_handler_state.store(0);
            std::thread runner([&] {
                stack_t alternate{};
                alternate.ss_sp = signal_stack.data();
                alternate.ss_size = signal_stack.size();
                if (!own_stack) (void)sigaltstack(&alternate, nullptr);
                run(code, cpu, 1u << 30);
                alternate.ss_flags = SS_DISABLE;
                if (!own_stack) (void)sigaltstack(&alternate, nullptr);
            });
            while (slot->load(std::memory_order_relaxed) < 1000) {}
            ASSERT_EQ(pthread_kill(runner.native_handle(), SIGUSR2), 0);
            while (g_handler_state.load() != 1) {}
            std::atomic<bool> changed{false};
            u64 at_return = 0;
            std::thread revoker([&] {
                EXPECT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::Read));
                at_return = slot->load(std::memory_order_seq_cst);
                changed.store(true);
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            EXPECT_FALSE(changed.load()) << "the handler's thread still has the old registers";
            g_handler_state.store(2);
            revoker.join();
            runner.join();
            EXPECT_EQ(slot->load(), at_return)
                << "a store completed after VirtualProtect had returned";
            expect_raise(cpu, true, kRsp + 0x20, kCode64 + 3);
            ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::ReadWrite));
        }
    }
    ASSERT_EQ(sigaction(SIGUSR2, &before, nullptr), 0);
}

// A block parked in a helper while the page it is about to use changes: by its
// own thread, by another, and from a guest callback that runs a chain of its
// own on another stack first.
std::function<void()> g_in_helper;
decltype(JitContext::write64) g_write64 = nullptr;

TEST_F(JitStackWindowTest, RevokedWhileInAHelper) {
    // mov [rsp+8],rax; mov [rbx],rcx; mov [rsp+0x10],rcx; mov rdx,[rsp+8]
    const Bytes code{0x48, 0x89, 0x44, 0x24, 0x08, 0x48, 0x89, 0x0B,
                     0x48, 0x89, 0x4C, 0x24, 0x10, 0x48, 0x8B, 0x54, 0x24, 0x08};
    // A store to a watched page always takes the helper.
    constexpr GuestAddr kWatched = kData64 + 0x300000;
    ASSERT_TRUE(m_memory->map_region(kWatched, 0x4000, MemoryProtection::ReadWrite));
    std::array<u8, 1> dirty{}, armed{};
    write_watch::register_region(kWatched, 0x4000, dirty.data(), armed.data(), false);
    m_memory->linear_watch_range_retain(kWatched, 0x4000);
    enum class Who { Self, OtherThread, NestedChain, NestedNoChange };
    for (Tier tier : kTiers) {
        for (Who who : {Who::Self, Who::OtherThread, Who::NestedChain, Who::NestedNoChange}) {
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " case " << static_cast<int>(who));
            use_tier(tier);
            place(code);
            const Bytes inner{0x50, 0x59, 0x48, 0x89, 0x44, 0x24, 0x08};  // push rax; pop rcx; mov [rsp+8],rax
            const GuestAddr inner_at = kCode64 + 0x800;
            ASSERT_TRUE(m_memory->write_bytes(inner_at, inner.data(), inner.size()));
            CompiledBlock* const nested = m_jit->compile(decode_at(inner, inner_at, inner_at));
            ASSERT_NE(nested, nullptr);
            CpuState warm = seeded();
            warm.gpr.rbx = kWatched;
            run(code, warm);
            ASSERT_FALSE(warm.pending_raise.active);
            const auto take = [&] {
                ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::Read));
            };
            const auto nest = [&] {
                CpuState other = seeded(kOther + 0x8000);
                other.rip = inner_at;
                (void)execute_like_dispatcher(*m_jit, *nested, other);
                EXPECT_FALSE(other.pending_raise.active);
                EXPECT_EQ(other.gpr.rcx, other.gpr.rax);
            };
            bool ran = false;
            g_in_helper = [&] {
                if (std::exchange(ran, true)) return;
                switch (who) {
                case Who::Self: take(); break;
                case Who::OtherThread: std::thread(take).join(); break;
                case Who::NestedChain: nest(); take(); nest(); break;
                case Who::NestedNoChange: nest(); break;
                }
            };
            JitContext& ctx = m_jit->jit_context_for_test();
            g_write64 = ctx.write64;
            ctx.write64 = [](JitContext* c, auto at, auto value) {
                g_in_helper();
                return g_write64(c, at, value);
            };
            CpuState cpu = seeded();
            cpu.gpr.rbx = kWatched;
            run(code, cpu);
            ctx.write64 = g_write64;
            ASSERT_TRUE(ran) << "[rbx] did not take the helper";
            EXPECT_EQ(m_memory->read_u64(kWatched).value(), cpu.gpr.rcx);
            if (who == Who::NestedNoChange) {
                EXPECT_FALSE(cpu.pending_raise.active);
                EXPECT_EQ(cpu.gpr.rdx, cpu.gpr.rax);
                EXPECT_EQ(m_memory->read_u64(kRsp + 0x10).value(), cpu.gpr.rcx);
            } else {
                expect_raise(cpu, true, kRsp + 0x10, kCode64 + 8);
                ASSERT_TRUE(m_memory->protect_region(kRsp, 0x1000, MemoryProtection::ReadWrite));
            }
        }
    }
    m_memory->linear_watch_range_release(kWatched, 0x4000);
    write_watch::unregister_region(kWatched);
}

// The same moment, with vector values that only a V register holds when the
// next stack access finds the window gone: leaving the block stores them.
TEST_F(JitStackWindowTest, VectorValuesOutliveARevocation) {
    const Bytes code{0x48, 0x89, 0x44, 0x24, 0x08,   // mov [rsp+8],rax
                     0x48, 0x89, 0x0B,               // mov [rbx],rcx: the helper
                     0x66, 0x0F, 0xFE, 0xCA,         // paddd xmm1,xmm2
                     0x66, 0x0F, 0xFE, 0xD9,         // paddd xmm3,xmm1
                     0x48, 0x8B, 0x54, 0x24, 0x08,   // mov rdx,[rsp+8]: leaves here
                     0x66, 0x0F, 0xFE, 0xCB,         // paddd xmm1,xmm3
                     0x66, 0x0F, 0xFE, 0xD9,         // paddd xmm3,xmm1
                     0x48, 0x89, 0x54, 0x24, 0x10};  // mov [rsp+10h],rdx
    constexpr GuestAddr kWatched = kData64 + 0x300000;
    ASSERT_TRUE(m_memory->map_region(kWatched, 0x4000, MemoryProtection::ReadWrite));
    std::array<u8, 1> dirty{}, armed{};
    write_watch::register_region(kWatched, 0x4000, dirty.data(), armed.data(), false);
    m_memory->linear_watch_range_retain(kWatched, 0x4000);
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(code);
        CpuState want = seeded();
        want.gpr.rbx = kWatched;
        Interpreter interp(want, *m_memory);
        interpret_to(interp, want, kCode64 + code.size());
        CpuState warm = seeded();
        warm.gpr.rbx = kWatched;
        run(code, warm);
        u32 revoked = 0;
        g_in_helper = [&] {
            ++revoked;
            stack_window::revoke(m_memory.get(), kStack, kStack + kStackSize);
        };
        JitContext& ctx = m_jit->jit_context_for_test();
        g_write64 = ctx.write64;
        ctx.write64 = [](JitContext* c, auto at, auto value) {
            g_in_helper();
            return g_write64(c, at, value);
        };
        const u64 left = m_left_inside;
        CpuState cpu = seeded();
        cpu.gpr.rbx = kWatched;
        run(code, cpu);
        ctx.write64 = g_write64;
        EXPECT_EQ(revoked, 1u);
        EXPECT_EQ(m_left_inside, left + 1) << "the block ran on";
        for (const CpuState* got : {&warm, &cpu}) {
            for (u8 x = 0; x < 16; ++x) {
                EXPECT_EQ(got->sse.xmm[x].u64_[0], want.sse.xmm[x].u64_[0]) << "xmm" << +x;
                EXPECT_EQ(got->sse.xmm[x].u64_[1], want.sse.xmm[x].u64_[1]) << "xmm" << +x;
            }
            for (u8 r = 0; r < 16; ++r) EXPECT_EQ(got->gpr.get64(r), want.gpr.get64(r)) << "gpr " << +r;
        }
    }
    m_memory->linear_watch_range_release(kWatched, 0x4000);
    write_watch::unregister_region(kWatched);
}

// Straight-line code of every kind that uses the stack, run while another
// thread takes the window away without pause (and changes nothing else): the
// result is the interpreter's, wherever each revocation caught the block.
class Program {
public:
    explicit Program(u32 seed) : m_rng(seed) {
        const u32 n = 6 + pick(14);
        for (u32 i = 0; i < n; ++i) add_one();
        while (m_pushed != 0) { emit({0x5A}); --m_pushed; }
        while (m_frames != 0) { emit({0x48, 0x83, 0xC4, 0x28}); --m_frames; }
        emit({0x48, 0x01, 0xC8});  // add rax,rcx: every arithmetic flag defined
    }
    const Bytes& code() const { return m_code; }

private:
    u32 pick(u32 n) { return static_cast<u32>(m_rng() % n); }
    void emit(std::initializer_list<u8> b) { m_code.insert(m_code.end(), b); }
    u8 slot(u32 align) { return static_cast<u8>(pick(0x70 / align) * align); }

    void add_one() {
        const u8 d8 = slot(8), d4 = slot(4), d1 = slot(1);
        // MOVAPS and PADDD want an aligned address; RSP starts aligned.
        const u8 d16 = static_cast<u8>(slot(16) + 8 * ((m_pushed + m_frames) & 1));
        switch (pick(51)) {
        case 0: emit({0x50}); ++m_pushed; break;                         // push rax
        case 1: emit({0x51}); ++m_pushed; break;                         // push rcx
        case 2: if (m_pushed) { emit({0x58}); --m_pushed; } break;       // pop rax
        case 3: if (m_pushed) { emit({0x5A}); --m_pushed; } break;       // pop rdx
        case 4: emit({0x48, 0x89, 0x44, 0x24, d8}); break;               // mov [rsp+d],rax
        case 5: emit({0x48, 0x8B, 0x4C, 0x24, d8}); break;               // mov rcx,[rsp+d]
        case 6: emit({0x89, 0x4C, 0x24, d4}); break;                     // mov [rsp+d],ecx
        case 7: emit({0x8B, 0x54, 0x24, d4}); break;                     // mov edx,[rsp+d]
        case 8: emit({0x88, 0x44, 0x24, d1}); break;                     // mov [rsp+d],al
        case 9: emit({0x0F, 0xB6, 0x44, 0x24, d1}); break;               // movzx eax,byte
        case 10: emit({0x0F, 0xB7, 0x4C, 0x24, d1}); break;              // movzx ecx,word (any alignment)
        case 11: emit({0x48, 0x63, 0x44, 0x24, d4}); break;              // movsxd rax,[rsp+d]
        case 12: emit({0x48, 0x01, 0x44, 0x24, d8}); break;              // add [rsp+d],rax
        case 13: emit({0x48, 0x03, 0x44, 0x24, d8}); break;              // add rax,[rsp+d]
        case 14: if (!m_pushed && m_frames < 2) { emit({0x48, 0x83, 0xEC, 0x28}); ++m_frames; } break;
        case 15: if (!m_pushed && m_frames) { emit({0x48, 0x83, 0xC4, 0x28}); --m_frames; } break;
        case 16: emit({0x48, 0x8D, 0x4C, 0x24, d8}); break;              // lea rcx,[rsp+d]
        case 17: emit({0x48, 0x39, 0x44, 0x24, d8, 0x41, 0x0F, 0x94, 0xC1}); break;  // cmp [],rax; sete r9b
        case 18: emit({0x48, 0x13, 0x44, 0x24, d8}); break;              // adc rax,[rsp+d]
        case 19: emit({0xFF, 0x44, 0x24, d4}); break;                    // inc dword [rsp+d]
        case 20: emit({0x48, 0xF7, 0x5C, 0x24, d8}); break;              // neg qword [rsp+d]
        case 21: emit({0xF0, 0x48, 0x0F, 0xC1, 0x44, 0x24, d8}); break;  // lock xadd [rsp+d],rax
        case 22: emit({0x48, 0x87, 0x54, 0x24, d8}); break;              // xchg [rsp+d],rdx
        case 23: emit({0x0F, 0x29, 0x4C, 0x24, d16}); break;             // movaps [rsp+d],xmm1
        case 24: emit({0x0F, 0x28, 0x54, 0x24, d16}); break;             // movaps xmm2,[rsp+d]
        case 25: emit({0x0F, 0x10, 0x5C, 0x24, d4}); break;              // movups xmm3,[rsp+d]
        case 26: emit({0x66, 0x0F, 0xFE, 0x4C, 0x24, d16}); break;       // paddd xmm1,[rsp+d]
        case 27: emit({0xF3, 0x0F, 0x10, 0x44, 0x24, d4}); break;        // movss xmm0,[rsp+d]
        case 28: emit({0xF2, 0x0F, 0x11, 0x4C, 0x24, d8}); break;        // movsd [rsp+d],xmm1
        case 29: emit({0xDF, 0x6C, 0x24, d8, 0xDF, 0x7C, 0x24, slot(8)}); break;  // fild/fistp qword
        case 30: emit({0x48, 0x8B, 0x43, d8}); break;                    // mov rax,[rbx+d]
        case 31: emit({0x48, 0x89, 0x53, d8}); break;                    // mov [rbx+d],rdx
        case 32: emit({0x48, 0xF7, 0x64, 0x24, d8, 0x48, 0x01, 0xC8}); break;  // mul qword [rsp+d]; add
        case 33: emit({0x48, 0xC1, 0x64, 0x24, d8, 0x03}); break;        // shl qword [rsp+d],3
        case 34: emit({0x0F, 0xBA, 0x6C, 0x24, d4, 0x05}); break;        // bts dword [rsp+d],5
        case 35: emit({0x48, 0x0F, 0x42, 0x44, 0x24, d8}); break;        // cmovb rax,[rsp+d]
        case 36: emit({0x48, 0x01, 0xD0, 0x0F, 0x92, 0x44, 0x24, d1}); break;  // add; setb [rsp+d]
        case 37:  // lea rdi,[rsp+0x40]; lea rsi,[rsp+8]; mov ecx,3; rep movsq
            emit({0x48, 0x8D, 0x7C, 0x24, 0x40, 0x48, 0x8D, 0x74, 0x24, 0x08,
                  0xB9, 0x03, 0x00, 0x00, 0x00, 0xF3, 0x48, 0xA5});
            break;
        case 38: emit({0x48, 0x89, 0x45, static_cast<u8>(0xE0 + slot(8) % 0x20)}); break;  // mov [rbp-d],rax
        case 39: emit({0x48, 0x3D, 0x11, 0x22, 0x33, 0x44, 0x48, 0x8B, 0x4C, 0x24, d8,
                       0x41, 0x0F, 0x92, 0xC0}); break;  // cmp rax,imm; mov rcx,[]; setb r8b
        case 40: emit({0xE8, 0, 0, 0, 0}); ++m_pushed; break;            // call $+5
        case 41: emit({0x48, 0xC7, 0x44, 0x24, d8, 0x78, 0x56, 0x34, 0x12}); break;  // mov qword [],imm
        case 42: emit({0x9C, 0x59}); break;                              // pushfq; pop rcx
        case 43: emit({0x72, 0x03, 0x48, 0xFF, 0xC0}); break;            // jb +3; inc rax
        case 44: emit({0x6A, 0x7F}); ++m_pushed; break;                  // push 0x7f
        case 45: emit({0x48, 0x2B, 0x44, 0x24, d8, 0x48, 0x89, 0x44, 0x24, slot(8)}); break;  // sub; mov
        case 46: emit({0x72, 0x07, 0x50, 0x48, 0x03, 0x4C, 0x24, d8, 0x5A}); break;
                 // jb +7; push rax; add rcx,[rsp+d]; pop rdx
        case 47: emit({0x0F, 0x11, 0x5C, 0x24, d4}); break;              // movups [rsp+d],xmm3
        case 48:  // movaps [rsp+d],xmm1; movaps xmm2,[rsp+d]; movdqa [rsp+e],xmm2
            emit({0x0F, 0x29, 0x4C, 0x24, d16, 0x0F, 0x28, 0x54, 0x24, d16,
                  0x66, 0x0F, 0x7F, 0x54, 0x24, static_cast<u8>((d16 + 0x20) % 0x70)});
            break;
        case 49: emit({0x66, 0x0F, 0xE7, 0x4C, 0x24, d16}); break;       // movntdq [rsp+d],xmm1
        case 50: {  // jb +1; push rax; mov rcx,[rsp+d]; mov [rsp+e],rcx; lea rsp,[rbp-n]
            const u32 back = 0u - (0x80 + 8 * m_pushed + 0x28 * m_frames);
            emit({0x72, 0x01, 0x50, 0x48, 0x8B, 0x4C, 0x24, d8,
                  0x48, 0x89, 0x4C, 0x24, static_cast<u8>(slot(8)), 0x48, 0x8D, 0xA5,
                  static_cast<u8>(back), static_cast<u8>(back >> 8),
                  static_cast<u8>(back >> 16), static_cast<u8>(back >> 24)});
            break;
        }
        default: break;
        }
    }

    std::mt19937 m_rng;
    Bytes m_code;
    u32 m_pushed = 0;
    u32 m_frames = 0;
};

TEST_F(JitStackWindowTest, ARevocationAnywhereChangesNoResult) {
    // tools: VITREO_TEST_STACK_WINDOW_SEEDS=<programs>[,<first>[,<runs>]] runs
    // more than the default two seconds' worth, or one program many times.
    u32 programs = 80, first = 0, runs = 300;
    if (const char* more = std::getenv("VITREO_TEST_STACK_WINDOW_SEEDS")) {
        ASSERT_GE(std::sscanf(more, "%u,%u,%u", &programs, &first, &runs), 1);
    }
    constexpr GuestAddr kArea = kRsp - 0x200;
    constexpr usize kAreaSize = 0x400;
    std::vector<u8> stack0(kAreaSize), data0(0x100), got(kAreaSize), got_data(0x100);
    std::mt19937_64 rng(7);
    // Doubles and integers that stay finite: small values in every qword.
    for (usize i = 0; i < stack0.size(); i += 8) {
        const u64 v = rng() & 0x3FFFFFFFull;
        std::memcpy(&stack0[i], &v, 8);
    }
    for (usize i = 0; i < data0.size(); i += 8) {
        const u64 v = rng() & 0x3FFFFFFFull;
        std::memcpy(&data0[i], &v, 8);
    }
    const auto reset = [&] {
        ASSERT_TRUE(m_memory->write_bytes(kArea, stack0.data(), stack0.size()));
        ASSERT_TRUE(m_memory->write_bytes(kData64 + 0x800, data0.data(), data0.size()));
    };
    u64 inside = 0;
    for (Tier tier : kTiers) {
        for (u32 seed = first; seed < first + programs; ++seed) {
            const Program program(seed);
            const Bytes& code = program.code();
            std::ostringstream text;
            for (u8 b : code) text << std::hex << std::setw(2) << std::setfill('0') << +b << ' ';
            SCOPED_TRACE(::testing::Message() << name_of(tier) << " seed " << seed << ": " << text.str());
            m_traces = (seed & 1) != 0;
            use_tier(tier);
            place(code);
            reset();
            CpuState want = seeded();
            {
                Interpreter interp(want, *m_memory);
                while (want.rip != kCode64 + code.size()) {
                    const ExecResult r = interp.step();
                    ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
                }
            }
            want.materialize_lazy_flags();
            std::vector<u8> want_stack(kAreaSize), want_data(0x100);
            ASSERT_TRUE(m_memory->read_bytes(kArea, want_stack.data(), want_stack.size()));
            ASSERT_TRUE(m_memory->read_bytes(kData64 + 0x800, want_data.data(), want_data.size()));

            const auto check = [&] {
                reset();
                CpuState cpu = seeded();
                run(code, cpu);
                cpu.materialize_lazy_flags();
                ASSERT_FALSE(cpu.pending_raise.active);
                for (u8 r = 0; r < 16; ++r) ASSERT_EQ(cpu.gpr.get64(r), want.gpr.get64(r)) << "gpr " << +r;
                ASSERT_EQ(cpu.flags.rflags, want.flags.rflags);
                for (u8 x = 0; x < 16; ++x) {
                    ASSERT_EQ(cpu.sse.xmm[x].u64_[0], want.sse.xmm[x].u64_[0]) << "xmm" << +x;
                    ASSERT_EQ(cpu.sse.xmm[x].u64_[1], want.sse.xmm[x].u64_[1]) << "xmm" << +x;
                }
                ASSERT_TRUE(m_memory->read_bytes(kArea, got.data(), got.size()));
                ASSERT_TRUE(m_memory->read_bytes(kData64 + 0x800, got_data.data(), got_data.size()));
                ASSERT_EQ(got, want_stack);
                ASSERT_EQ(got_data, want_data);
            };
            check();
            if (HasFatalFailure()) return;
            std::atomic<bool> stop{false};
            std::thread revoker([&] {
                u32 spin = seed;
                while (!stop.load(std::memory_order_relaxed)) {
                    stack_window::revoke(m_memory.get(), kStack, kStack + kStackSize);
                    for (u32 i = 0; i < (spin = spin * 1103515245u + 12345u) >> 24; ++i) {
                        __asm__ volatile("" ::: "memory");
                    }
                }
            });
            m_left_inside = 0;
            for (u32 i = 0; i < runs && !HasFatalFailure(); ++i) check();
            stop.store(true);
            revoker.join();
            inside += m_left_inside;
            if (HasFatalFailure()) return;
        }
    }
    EXPECT_GT(inside, 0u) << "no revocation caught a block between its instructions";
}

// Fibers: a program that switches between stacks gets each window back, and a
// range that was taken away while it was not in use does not come back.
TEST_F(JitStackWindowTest, SwitchingStacks) {
    for (Tier tier : kTiers) {
        SCOPED_TRACE(name_of(tier));
        use_tier(tier);
        place(frame_code());
        const GuestAddr stacks[] = {kRsp, kOther + 0x8000};
        for (int i = 0; i < 20; ++i) {
            CpuState cpu = seeded(stacks[i & 1]);
            run(frame_code(), cpu);
            ASSERT_FALSE(cpu.pending_raise.active);
            EXPECT_EQ(cpu.gpr.rcx, cpu.gpr.rax);
        }
        EXPECT_EQ(m_declined, 0u);
        CpuState cpu = seeded(stacks[0]);
        run(frame_code(), cpu);
        // The other stack's range is a spare now; its page goes read-only.
        const GuestAddr page = (kOther + 0x8000 - 0x18) & ~u64{0xFFF};
        ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::Read));
        cpu = seeded(stacks[1]);
        run(frame_code(), cpu);
        if (cpu.pending_raise.active) {
            expect_raise(cpu, true, kOther + 0x8000 - 8, kCode64);
        } else {
            EXPECT_EQ(cpu.rip, kCode64) << "a push onto a read-only page went through";
        }
        ASSERT_TRUE(m_memory->protect_region(page, 0x1000, MemoryProtection::ReadWrite));
    }
}

}  // namespace
