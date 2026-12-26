// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// A partial-flag writer followed by a direct flag writer, in the interpreter.
//
// RCL/RCR/ROL/ROR, BT*, STC/CLC/CMC and ADCX/ADOX write CF or OF through
// CpuState::write_cf_only / write_of_only, which also set a "forced" overlay
// that outranks a pending lazy FlagOp. Most other flag writers store straight
// into RFLAGS. With nothing pending, the overlay used to survive such a
// direct write, so the next reader of the flag (Jcc, SETcc, ADC, another
// RCL) saw the older instruction's carry.
//
// The first case is a sequence from a real guest; its expected values were
// measured on x86 silicon (Windows 11):
//   mov edi,0xb2ac2766; xor r10d,r10d; or r10d,0x60a16530;
//   sub r10d,0x93a169bf; adc r10d,edi      -> flags & 0x8d5 = 0x805
//   rcl edi,30                             -> CF = 1, edi = 0xb65584ec
//   shrd r10d,edi,21                       -> flags & 0xc5 = 0x080 (CF = 0),
//                                             r10d = 0xac2763fd; JAE taken
// The others follow from the Intel SDM (SHL: CF is the last bit shifted out;
// IMUL: CF = OF = 0 when the result fits; BSF: ZF from the source).

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include <gtest/gtest.h>
#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::cpu;

namespace {

constexpr u64 kCode = 0x1000;

class FlagOverlayDirectWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->map_region(0x1000, 0x20000,
                                         MemoryProtection::ReadWrite));
    }

    // Run `code` to its end through the interpreter, one instruction after
    // another with nothing settling the flags in between, as inside one
    // interpreted block.
    void run(const std::vector<u8>& code, CpuState& cpu) {
        ASSERT_TRUE(m_memory->write_bytes(kCode, code.data(), code.size()));
        cpu.rip = kCode;
        Interpreter interp(cpu, *m_memory);
        const u64 end = kCode + code.size();
        for (int i = 0; i < 32 && cpu.rip < end; ++i) {
            ExecResult r = interp.step();
            ASSERT_TRUE(r == ExecResult::Continue || r == ExecResult::Branch);
        }
        ASSERT_EQ(cpu.rip, end);
    }

    static CpuState fresh() {
        CpuState cpu;
        cpu.init_long_mode();
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        return cpu;
    }

    std::unique_ptr<GuestMemory> m_memory;
};

TEST_F(FlagOverlayDirectWriterTest, ShrdCarryReplacesRclCarry) {
    const std::vector<u8> code{
        0xBF, 0x66, 0x27, 0xAC, 0xB2,              // mov edi, 0xb2ac2766
        0x45, 0x31, 0xD2,                          // xor r10d, r10d
        0x41, 0x81, 0xCA, 0x30, 0x65, 0xA1, 0x60,  // or  r10d, 0x60a16530
        0x41, 0x81, 0xEA, 0xBF, 0x69, 0xA1, 0x93,  // sub r10d, 0x93a169bf
        0x41, 0x11, 0xFA,                          // adc r10d, edi
        0xC1, 0xD7, 0x1E,                          // rcl edi, 30
        0x41, 0x0F, 0xAC, 0xFA, 0x15,              // shrd r10d, edi, 21
    };
    auto cpu = fresh();
    run(code, cpu);
    EXPECT_EQ(cpu.gpr.get32(static_cast<u8>(RegIndex::RDI)), 0xB65584ECu);
    EXPECT_EQ(cpu.gpr.get32(10), 0xAC2763FDu);
    // What a following JAE / JB / ADC reads.
    EXPECT_FALSE(cpu.lazy_cf());
    EXPECT_EQ(cpu.try_lazy_condition(0x3), 1);  // AE
    EXPECT_EQ(cpu.try_lazy_condition(0x2), 0);  // B
    cpu.materialize_lazy_flags();
    EXPECT_EQ(cpu.flags.rflags & 0xC5u, 0x080u);
}

TEST_F(FlagOverlayDirectWriterTest, ShiftCarryReplacesStcCarry) {
    // stc ; shl eax, 1   with EAX = 1: the bit shifted out is 0.
    const std::vector<u8> code{0xF9, 0xD1, 0xE0};
    auto cpu = fresh();
    cpu.gpr.set32(0, 1);
    run(code, cpu);
    EXPECT_EQ(cpu.gpr.get32(0), 2u);
    EXPECT_FALSE(cpu.lazy_cf());
    EXPECT_EQ(cpu.try_lazy_condition(0x3), 1);
    cpu.materialize_lazy_flags();
    EXPECT_FALSE(cpu.flags.cf());
}

TEST_F(FlagOverlayDirectWriterTest, ImulCarryAndOverflowReplaceRotateFlags) {
    // mov eax, 0x80000001 ; rol eax, 1 (CF = 1, OF = 1: MSB(result) ^ CF,
    // result 3) ; imul eax, eax, 3 -> 9, CF = OF = 0.
    const std::vector<u8> code{0xB8, 0x01, 0x00, 0x00, 0x80, 0xD1, 0xC0,
                               0x6B, 0xC0, 0x03};
    auto cpu = fresh();
    run(code, cpu);
    EXPECT_EQ(cpu.gpr.get32(0), 9u);
    EXPECT_FALSE(cpu.lazy_cf());
    EXPECT_EQ(cpu.try_lazy_condition(0x0), 0);  // O
    EXPECT_EQ(cpu.try_lazy_condition(0x1), 1);  // NO
    cpu.materialize_lazy_flags();
    EXPECT_FALSE(cpu.flags.cf());
    EXPECT_FALSE(cpu.flags.of());
}

TEST_F(FlagOverlayDirectWriterTest, PartialWriterStillPreservesTheOtherFlags) {
    // xor eax, eax (ZF = 1) ; stc: CF is forced, ZF is still the XOR's.
    const std::vector<u8> code{0x31, 0xC0, 0xF9};
    auto cpu = fresh();
    run(code, cpu);
    EXPECT_TRUE(cpu.lazy_cf());
    EXPECT_EQ(cpu.try_lazy_condition(0x4), 1);  // E
    EXPECT_EQ(cpu.try_lazy_condition(0x6), 1);  // BE (CF or ZF)
    cpu.materialize_lazy_flags();
    EXPECT_TRUE(cpu.flags.cf());
    EXPECT_TRUE(cpu.flags.zf());
}

}  // namespace
