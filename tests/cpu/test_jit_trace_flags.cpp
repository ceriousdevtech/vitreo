// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Flags in x64 traces: the shapes test_jit_flag_fuzz.cpp's trace programs
// found wrong, each against the interpreter in both tiers.

#include "jit_parity_64_fixture.hpp"

namespace {

constexpr GuestAddr kData = 0x3000;
constexpr GuestAddr kUnmapped = 0x40000;

class JitTraceFlagsTest : public JitParity64Test,
                          public ::testing::WithParamInterface<bool> {
protected:
    void SetUp() override {
        JitParity64Test::SetUp();
        JitCompiler::set_ir_tier_threshold_for_test(GetParam() ? 0 : 1 << 30);
        m_compare_memory = true;
    }
    void TearDown() override {
        JitCompiler::set_ir_tier_threshold_for_test(-1);
        JitParity64Test::TearDown();
    }

    /// Both engines from the same state, to the end of the program (a HLT
    /// follows @p code) or to the first fault.
    void run(std::vector<u8> code, const std::function<void(CpuState&)>& setup,
             bool faults = false) {
        const GuestAddr end = 0x1000 + code.size();
        code.push_back(0xF4);
        const std::vector<u8> data(0x100, 0);
        CpuState cpu[2];
        std::vector<u8> memory[2];
        for (int engine = 0; engine < 2; ++engine) {
            ASSERT_TRUE(m_memory->write_bytes(0x1000, code.data(), code.size()));
            ASSERT_TRUE(m_memory->write_bytes(kData, data.data(), data.size()));
            CpuState& c = cpu[engine];
            init_cpu(c);
            c.gpr.set64(RBX, kData);
            c.gpr.set64(RSI, kUnmapped);
            setup(c);
            bool faulted = false;
            if (engine == 0) {
                Interpreter interp(c, *m_memory);
                for (int i = 0; i < 64 && c.rip != end && !faulted; ++i) {
                    faulted = interp.step() == ExecResult::Exception;
                }
            } else {
                for (int i = 0; i < 16 && c.rip != end && !faulted; ++i) {
                    const u64 at = c.rip - 0x1000;
                    BasicBlock block = build_block(code.data() + at, end - c.rip);
                    block.start_addr = c.rip;
                    CompiledBlock* compiled = m_jit->compile(block);
                    ASSERT_NE(compiled, nullptr);
                    test::execute_like_dispatcher(*m_jit, *compiled, c);
                    faulted = c.pending_raise.active;
                }
            }
            EXPECT_EQ(faulted, faults) << (engine ? "jit" : "interpreter");
            c.materialize_lazy_flags();
            memory[engine].resize(data.size());
            ASSERT_TRUE(m_memory->read_bytes(kData, memory[engine].data(), data.size()));
        }
        EXPECT_EQ(cpu[0].rip, cpu[1].rip);
        for (int r = 0; r < 16; ++r) {
            EXPECT_EQ(cpu[0].gpr.get64(r), cpu[1].gpr.get64(r)) << gpr_name64(r);
        }
        EXPECT_EQ(memory[0], memory[1]);
        EXPECT_EQ(cpu[0].flags.cf(), cpu[1].flags.cf());
        EXPECT_EQ(cpu[0].flags.zf(), cpu[1].flags.zf());
        EXPECT_EQ(cpu[0].flags.sf(), cpu[1].flags.sf());
        EXPECT_EQ(cpu[0].flags.pf(), cpu[1].flags.pf());
    }
};

std::string tier_of(const ::testing::TestParamInfo<bool>& info) {
    return info.param ? "Tier1" : "Tier0";
}

}  // namespace

// BT writes CF and leaves ZF alone (Intel SDM Vol. 2A BT), so the SETNE reads
// the SUB's ZF. The SUB's record had been taken as dead because the SETNE was
// thought to read the SUB's host flags.
TEST_P(JitTraceFlagsTest, ZfOutlivesABitTest) {
    for (const u32 value : {0u, 5u}) {
        run({0x44, 0x29, 0x43, 0x20,              // sub [rbx+20h], r8d
             0x41, 0x0F, 0xBA, 0xE1, 0x1B,        // bt r9d, 27
             0x41, 0x0F, 0x95, 0xC2,              // setne r10b
             0x85, 0xC0},                         // test eax, eax
            [&](CpuState& c) { c.gpr.set64(R8, value); });
    }
}

// The taken path reaches the faulting load with the first TEST's flags; the
// ADD between them never ran.
TEST_P(JitTraceFlagsTest, FaultAfterAJoinShowsTheFlagsOfThePathThatRan) {
    for (const u32 value : {0u, 1u}) {
        run({0x45, 0x84, 0xCC,                                // test r12b, r9b
             0x75, 0x07,                                      // jne L
             0x49, 0x81, 0xC0, 0xFF, 0x0F, 0x00, 0x00,        // add r8, 0xfff
             0x48, 0x8B, 0x06,                                // L: mov rax, [rsi]
             0x85, 0xED},                                     // test ebp, ebp
            [&](CpuState& c) {
                c.gpr.set64(static_cast<u8>(RegIndex::R12), value);
                c.gpr.set64(R9, 1);
                c.gpr.set64(R8, ~u64{0});
            }, /*faults=*/true);
    }
}

TEST_P(JitTraceFlagsTest, FaultAfterAPartialWriterShowsItsCarry) {
    for (const u64 value : {u64{0xBDBD}, u64{0x4242}}) {
        run({0x85, 0xD2,                    // test edx, edx
             0x66, 0x41, 0xD1, 0xC8,        // ror r8w, 1
             0x44, 0x89, 0x16,              // mov [rsi], r10d
             0x4C, 0x2B, 0xCF},             // sub r9, rdi
            [&](CpuState& c) { c.gpr.set64(R8, value); }, /*faults=*/true);
    }
}

// The JB leaves with the ADD's carry, which the ADC at its target reads.
TEST_P(JitTraceFlagsTest, CarryReachesTheTargetOfASkippingBranch) {
    for (const u32 value : {0xFFFFFFFFu, 1u}) {
        run({0x44, 0x01, 0x4B, 0x20,                          // add [rbx+20h], r9d
             0x72, 0x0E,                                      // jb L
             0x48, 0xF7, 0xC5, 0x42, 0xC4, 0x45, 0xE7,        // test rbp, imm32
             0x71, 0x0A,                                      // jno E
             0x44, 0x0F, 0x11, 0x4B, 0x60,                    // movups [rbx+60h], xmm9
             0x66, 0x44, 0x11, 0x5B, 0x2A,                    // L: adc [rbx+2ah], r11w
             0x90},                                           // E:
            [&](CpuState& c) {
                c.gpr.set64(R9, value);
                c.gpr.set64(R8, 1);
            });
        run({0x44, 0x01, 0x43, 0x20,                          // add [rbx+20h], r8d
             0x44, 0x01, 0x4B, 0x20,                          // add [rbx+20h], r9d
             0x72, 0x0E,                                      // jb L
             0x48, 0xF7, 0xC5, 0x42, 0xC4, 0x45, 0xE7,        // test rbp, imm32
             0x71, 0x0A,                                      // jno E
             0x44, 0x0F, 0x11, 0x4B, 0x60,                    // movups [rbx+60h], xmm9
             0x66, 0x44, 0x11, 0x5B, 0x2A,                    // L: adc [rbx+2ah], r11w
             0x90},                                           // E:
            [&](CpuState& c) {
                c.gpr.set64(R9, value);
                c.gpr.set64(R8, 1);
            });
    }
}

INSTANTIATE_TEST_SUITE_P(Tiers, JitTraceFlagsTest, ::testing::Bool(), tier_of);
