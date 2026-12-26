// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Mixed-tier traces (jit_mixed_tier.cpp): that a trace is really cut into
// segments, and what test_jit_flag_fuzz.cpp's trace programs do not generate:
// long loops, rounding-mode changes, delegated instructions and UD2 islands.

#include "jit_parity_64_fixture.hpp"

namespace {

constexpr GuestAddr kData = 0x3000;

class JitMixedTierTest : public JitParity64Test {
protected:
    void SetUp() override {
        JitParity64Test::SetUp();
        JitCompiler::set_ir_tier_threshold_for_test(0);
    }
    void TearDown() override {
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        JitParity64Test::TearDown();
    }

    /// Runs @p code (one block) in both engines until RIP reaches its end or
    /// an exception is raised, and compares everything.
    void run(const std::vector<u8>& code, const std::function<void(CpuState&)>& setup,
             bool raises = false, usize min_segments = 2) {
        const GuestAddr end = 0x1000 + code.size();
        ASSERT_TRUE(m_memory->write_bytes(0x1000, code.data(), code.size()));
        const std::vector<u8> before = data();
        CpuState expected, actual;
        for (CpuState* c : {&expected, &actual}) {
            init_cpu(*c);
            c->gpr.set64(RBX, kData);
            setup(*c);
        }
        {
            vitreo::math::apply_sse_rounding(expected.sse.mxcsr);
            vitreo::math::discard_sse_exceptions();
            Interpreter interp(expected, *m_memory);
            bool raised = false;
            for (u64 i = 0; i < 20'000'000 && expected.rip != end && !raised; ++i) {
                const ExecResult r = interp.step();
                raised = r != ExecResult::Continue && r != ExecResult::Branch;
            }
            EXPECT_EQ(raised, raises);
            expected.sse.mxcsr |= vitreo::math::harvest_sse_exceptions();
            vitreo::math::apply_sse_rounding(0x1F80);
        }
        const std::vector<u8> expected_data = data();
        ASSERT_TRUE(m_memory->write_bytes(kData, before.data(), before.size()));

        const BasicBlock block = build_block(code.data(), code.size());
        CompiledBlock* compiled = m_jit->compile(block);
        ASSERT_NE(compiled, nullptr);
        EXPECT_GE(m_jit->mixed_segment_count(), min_segments);
        for (int hop = 0; hop < 4096 && actual.rip == 0x1000; ++hop) {
            test::execute_like_dispatcher(*m_jit, *compiled, actual);
            if (actual.pending_raise.active) break;
        }
        if (raises) {
            EXPECT_TRUE(actual.pending_raise.active || actual.rip != end);
        }
        for (int r = 0; r < 16; ++r) {
            EXPECT_EQ(expected.gpr.get64(r), actual.gpr.get64(r)) << gpr_name64(r);
            EXPECT_EQ(expected.sse.xmm[r].u64_[0], actual.sse.xmm[r].u64_[0]) << "xmm" << r;
            EXPECT_EQ(expected.sse.xmm[r].u64_[1], actual.sse.xmm[r].u64_[1]) << "xmm" << r;
        }
        EXPECT_EQ(expected.rip, actual.rip);
        expected.materialize_lazy_flags();
        actual.materialize_lazy_flags();
        EXPECT_EQ(expected.flags.rflags & 0x8D5u, actual.flags.rflags & 0x8D5u);
        EXPECT_EQ(expected_data, data());
    }

    std::vector<u8> data() {
        std::vector<u8> bytes(0x100);
        EXPECT_TRUE(m_memory->read_bytes(kData, bytes.data(), bytes.size()));
        return bytes;
    }
};

}  // namespace

TEST_F(JitMixedTierTest, ABranchOverCodeOfTheSameTraceStaysInTheTrace) {
    for (const u64 value : {0u, 1u}) {
        run({0x48, 0x85, 0xC0,              // test rax, rax
             0x74, 0x0C,                    // je L
             0x48, 0x83, 0xC1, 0x05,        // add rcx, 5
             0x48, 0x01, 0xCA,              // add rdx, rcx
             0xD9, 0xE8,                    // fld1 (tier 0)
             0xDD, 0x5B, 0x40,              // fstp qword [rbx+40h]
             0x4C, 0x8D, 0x04, 0x11,        // L: lea r8, [rcx+rdx]
             0x49, 0x29, 0xC0,              // sub r8, rax
             0x4D, 0x89, 0xC1},             // mov r9, r8
            [&](CpuState& c) { c.gpr.set64(RAX, value); c.gpr.set64(RDX, 3); });
    }
}

// 200,000 turns: past the in-block iteration cap, so the loop also leaves
// for the dispatcher and comes back in.
TEST_F(JitMixedTierTest, ALoopCrossesItsSegmentsOnEveryTurn) {
    run({0x48, 0x83, 0xC0, 0x03,        // add rax, 3
         0xA8, 0x01,                    // test al, 1
         0x75, 0x06,                    // jne L
         0x48, 0xFF, 0xC2,              // inc rdx
         0x49, 0x01, 0xD0,              // add r8, rdx
         0x49, 0x31, 0xC1,              // L: xor r9, rax
         0xD9, 0xE8,                    // fld1 (tier 0)
         0xDD, 0x5B, 0x40,              // fstp qword [rbx+40h]
         0x49, 0x01, 0xC2,              // add r10, rax
         0x48, 0xFF, 0xC9,              // dec rcx
         0x75, 0xE2},                   // jne start
        [](CpuState& c) { c.gpr.set64(RCX, 200'000); });
}

// LDMXCSR (tier 0) between additions: each side uses its own rounding mode
// (Intel SDM Vol. 1 10.2.3.1), and the loop goes back to the first one.
TEST_F(JitMixedTierTest, ARoundingChangeReachesTheNextSegment) {
    const u32 down = 0x3F80, up = 0x5F80;
    const double third = 1.0 / 3.0, big = 1e16;
    ASSERT_TRUE(m_memory->write_bytes(kData, reinterpret_cast<const u8*>(&down), 4));
    ASSERT_TRUE(m_memory->write_bytes(kData + 4, reinterpret_cast<const u8*>(&up), 4));
    run({0x0F, 0xAE, 0x13,              // ldmxcsr [rbx]
         0xF2, 0x0F, 0x58, 0xC1,        // addsd xmm0, xmm1
         0x48, 0x01, 0xD0,              // add rax, rdx
         0x48, 0x89, 0xC6,              // mov rsi, rax
         0x0F, 0xAE, 0x53, 0x04,        // ldmxcsr [rbx+4]
         0xF2, 0x0F, 0x58, 0xD1,        // addsd xmm2, xmm1
         0x48, 0x01, 0xF0,              // add rax, rsi
         0x48, 0x89, 0xC7,              // mov rdi, rax
         0x48, 0xFF, 0xC9,              // dec rcx
         0x75, 0xE0},                   // jne start
        [&](CpuState& c) {
            c.gpr.set64(RCX, 5);
            c.gpr.set64(RDX, 7);
            std::memcpy(&c.sse.xmm[0].u64_[0], &big, 8);
            std::memcpy(&c.sse.xmm[1].u64_[0], &third, 8);
            std::memcpy(&c.sse.xmm[2].u64_[0], &big, 8);
        }, false, 0);
}

TEST_F(JitMixedTierTest, ATrapIslandRunsOnlyWhenItsBranchFallsThrough) {
    for (const u64 value : {0u, 1u}) {
        run({0xD9, 0xE8,                // fld1 (tier 0)
             0xDD, 0x5B, 0x40,          // fstp qword [rbx+40h]
             0x48, 0x01, 0xD1,          // add rcx, rdx
             0x48, 0x89, 0xCF,          // mov rdi, rcx
             0x48, 0x85, 0xC0,          // test rax, rax
             0x75, 0x02,                // jne L
             0x0F, 0x0B,                // ud2
             0x48, 0x01, 0xC8,          // L: add rax, rcx
             0x48, 0x89, 0xC6,          // mov rsi, rax
             0x48, 0x29, 0xD6},         // sub rsi, rdx
            [&](CpuState& c) { c.gpr.set64(RAX, value); c.gpr.set64(RDX, 9); },
            /*raises=*/value == 0);
    }
}

// The instruction after a conditional branch has no tier-1 lowering: the
// branch still ends a tier-1 segment, and both its edges are right.
TEST_F(JitMixedTierTest, ASegmentMayEndInAConditionalBranch) {
    for (const u64 value : {0u, 1u}) {
        run({0x48, 0x01, 0xD1,          // add rcx, rdx
             0x48, 0x89, 0xCF,          // mov rdi, rcx
             0x48, 0x85, 0xC0,          // test rax, rax
             0x75, 0x0B,                // jne end
             0xD9, 0xE8,                // fld1 (tier 0)
             0xDD, 0x5B, 0x40,          // fstp qword [rbx+40h]
             0x48, 0x01, 0xC8,          // add rax, rcx
             0x48, 0x89, 0xC6},         // mov rsi, rax
            [&](CpuState& c) { c.gpr.set64(RAX, value); c.gpr.set64(RDX, 9); });
        EXPECT_EQ(m_jit->mixed_segment_count(), 3u);
    }
}

// A trace with more unsupported instructions than the planner tries keeps the
// tier-1 segments it found.
TEST_F(JitMixedTierTest, ALongTraceKeepsItsSegmentsPastTheAttemptBound) {
    std::vector<u8> code;
    const auto add = [&](std::initializer_list<u8> bytes) {
        code.insert(code.end(), bytes);
    };
    for (int k = 0; k < 50; ++k) add({0x48, 0x01, 0xC1, 0x48, 0x31, 0xCA});  // add rcx, rax ; xor rdx, rcx
    for (int k = 0; k < 40; ++k) add({0xD9, 0xE8, 0xDD, 0xD8});              // fld1 ; fstp st0
    run(code, [](CpuState& c) { c.gpr.set64(RAX, 5); });
}

// Instructions without a stencil of their own reach the interpreter through a
// delegate whose code names the decoded instruction, on every turn.
TEST_F(JitMixedTierTest, ADelegatedInstructionRunsInsideASegment) {
    run({0x49, 0x01, 0xC8,              // add r8, rcx
         0x4D, 0x89, 0xC1,              // mov r9, r8
         0x49, 0xC1, 0xE1, 0x02,        // shl r9, 2
         0x9F,                          // lahf
         0xD9, 0xE8,                    // fld1
         0xDD, 0x5B, 0x40,              // fstp qword [rbx+40h]
         0x4D, 0x01, 0xCA,              // add r10, r9
         0x4D, 0x89, 0xD3,              // mov r11, r10
         0x49, 0x83, 0xEB, 0x01,        // sub r11, 1
         0x48, 0xFF, 0xC9,              // dec rcx
         0x75, 0xE1},                   // jne start
        [](CpuState& c) { c.gpr.set64(RCX, 9); });
}

namespace {

void set_floats(CpuState& c) {
    for (u32 r = 0; r < 16; ++r) {
        for (u32 k = 0; k < 4; ++k) {
            const float v = static_cast<float>(r + 1) + 0.25f * static_cast<float>(k);
            std::memcpy(reinterpret_cast<u8*>(&c.sse.xmm[r].u64_[0]) + 4 * k, &v, 4);
        }
    }
}

}  // namespace

// Tier 1 keeps XMM registers in host registers and stores them late: the
// stencils after it and the branch around them both read CpuState.
TEST_F(JitMixedTierTest, VectorRegistersReachTheNextSegmentOnBothPaths) {
    for (const u64 value : {0u, 1u}) {
        run({0x0F, 0x58, 0xC1,          // addps xmm0, xmm1
             0x0F, 0x28, 0xD0,          // movaps xmm2, xmm0
             0x48, 0x85, 0xC0,          // test rax, rax
             0x74, 0x0C,                // je L
             0x0F, 0x59, 0xD1,          // mulps xmm2, xmm1
             0x48, 0x83, 0xC1, 0x05,    // add rcx, 5
             0xD9, 0xE8,                // fld1 (tier 0)
             0xDD, 0x5B, 0x40,          // fstp qword [rbx+40h]
             0x0F, 0x58, 0xC2,          // L: addps xmm0, xmm2
             0x0F, 0x28, 0xD8,          // movaps xmm3, xmm0
             0x49, 0x89, 0xC9,          // mov r9, rcx
             0x49, 0x01, 0xC1},         // add r9, rax
            [&](CpuState& c) { set_floats(c); c.gpr.set64(RAX, value); });
    }
}

TEST_F(JitMixedTierTest, AFaultInALaterSegmentShowsTheVectorRegisters) {
    run({0x0F, 0x58, 0xE1,              // addps xmm4, xmm1
         0x48, 0x01, 0xD1,              // add rcx, rdx
         0x48, 0x89, 0xCE,              // mov rsi, rcx
         0xD9, 0xE8,                    // fld1 (tier 0)
         0xDD, 0x5B, 0x40,              // fstp qword [rbx+40h]
         0x0F, 0x58, 0xC1,              // addps xmm0, xmm1
         0x0F, 0x5C, 0xE0,              // subps xmm4, xmm0
         0x48, 0x8B, 0x10,              // mov rdx, [rax]
         0x0F, 0x58, 0xC4,              // addps xmm0, xmm4
         0x48, 0x01, 0xD1},             // add rcx, rdx
        [](CpuState& c) { set_floats(c); c.gpr.set64(RAX, 0x7777'0000); },
        /*raises=*/true);
}

// Intel SDM Vol. 1 11.5.2: an unmasked Invalid makes MINPS raise #XM. Tier 1
// leaves that to the interpreter, before the trace's first instruction.
TEST_F(JitMixedTierTest, AnUnmaskedMinimumRefusesTheTraceAtItsEntry) {
    const std::vector<u8> code{0xD9, 0xE8,              // fld1 (tier 0)
                               0xDD, 0x5B, 0x40,        // fstp qword [rbx+40h]
                               0x48, 0x01, 0xD1,        // add rcx, rdx
                               0x0F, 0x5D, 0xC1,        // minps xmm0, xmm1
                               0x0F, 0x58, 0xD0,        // addps xmm2, xmm0
                               0x48, 0x89, 0xCE};       // mov rsi, rcx
    run(code, set_floats);
    ASSERT_TRUE(m_memory->write_bytes(0x1000, code.data(), code.size()));
    CpuState cpu;
    init_cpu(cpu);
    cpu.gpr.set64(RBX, kData);
    set_floats(cpu);
    cpu.sse.mxcsr = 0x1F00;             // IM clear
    const u64 rcx = cpu.gpr.get64(RCX);
    CompiledBlock* compiled = m_jit->compile(build_block(code.data(), code.size()));
    ASSERT_NE(compiled, nullptr);
    ASSERT_GE(m_jit->mixed_segment_count(), 2u);
    EXPECT_EQ(m_jit->execute(*compiled, cpu), JitExecResult::Unsupported);
    EXPECT_EQ(cpu.rip, 0x1000u);
    EXPECT_EQ(cpu.gpr.get64(RCX), rcx);
}
