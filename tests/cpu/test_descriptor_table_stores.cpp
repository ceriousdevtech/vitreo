// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// SGDT, SIDT, SLDT, STR and SMSW in user mode (Intel SDM Vol. 2). What
// 64-bit Windows shows a user-mode caller, measured by
// tools/oracle_probe/descriptor_table_insn_probe (.expected, x64 and WoW64):
//   sgdt: writes 10 bytes (6 in 32-bit mode), limit 7Fh, kernel-space base
//   sidt: writes 10 bytes (6), limit FFFh, kernel-space base
//   sldt eax: 0          str eax: 40h
//   smsw eax: low word 0033h, upper word written
//   sldt/str/smsw m16: write 2 bytes

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/interpreter/interpreter.hpp"
#include <gtest/gtest.h>
#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::cpu;

namespace {

constexpr u64 kCode = 0x1000;
constexpr u64 kData = 0x8000;

class DescriptorTableStoreTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        m_memory = std::make_unique<GuestMemory>();
        ASSERT_TRUE(m_memory->map_region(0x1000, 0x20000, MemoryProtection::ReadWrite));
        for (u32 i = 0; i < 32; ++i) ASSERT_TRUE(m_memory->write_u8(kData + i, 0xEE));
    }

    CpuState run(const std::vector<u8>& code) {
        CpuState cpu;
        if (GetParam()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.set64(static_cast<u8>(RegIndex::RSP), 0x10000);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RAX), 0xEEEEEEEEEEEEEEEEull);
        cpu.gpr.set64(static_cast<u8>(RegIndex::RBX), kData);
        EXPECT_TRUE(m_memory->write_bytes(kCode, code.data(), code.size()));
        cpu.rip = kCode;
        Interpreter interp(cpu, *m_memory);
        const ExecResult r = interp.step();
        EXPECT_TRUE(r == ExecResult::Continue);
        EXPECT_EQ(cpu.rip, kCode + code.size());
        return cpu;
    }

    u32 bytes_written() {
        u32 n = 32;
        while (n > 0 && m_memory->read_u8(kData + n - 1).value() == 0xEE) --n;
        return n;
    }

    std::unique_ptr<GuestMemory> m_memory;
};

TEST_P(DescriptorTableStoreTest, SgdtAndSidtStoreLimitAndKernelBase) {
    const bool long_mode = GetParam();
    for (const bool gdt : {true, false}) {
        SCOPED_TRACE(gdt ? "sgdt" : "sidt");
        for (u32 i = 0; i < 32; ++i) ASSERT_TRUE(m_memory->write_u8(kData + i, 0xEE));
        // 0F 01 /0 [rbx] and 0F 01 /1 [rbx]
        run({0x0F, 0x01, static_cast<u8>(gdt ? 0x03 : 0x0B)});
        EXPECT_EQ(bytes_written(), long_mode ? 10u : 6u);
        EXPECT_EQ(m_memory->read_u16(kData).value(), gdt ? 0x7Fu : 0xFFFu);
        if (long_mode) {
            EXPECT_GE(m_memory->read_u64(kData + 2).value(), 0xFFFF800000000000ull);
        } else {
            EXPECT_GE(m_memory->read_u32(kData + 2).value(), 0x80000000u);
        }
    }
}

TEST_P(DescriptorTableStoreTest, SelectorAndStatusWordRegisterForms) {
    // sldt eax ; str eax ; smsw eax
    EXPECT_EQ(run({0x0F, 0x00, 0xC0}).gpr.get32(0), 0u);
    EXPECT_EQ(run({0x0F, 0x00, 0xC8}).gpr.get32(0), 0x40u);
    const u32 msw = run({0x0F, 0x01, 0xE0}).gpr.get32(0);
    EXPECT_EQ(msw & 0xFFFFu, 0x0033u);
    EXPECT_NE(msw >> 16, 0xEEEEu);  // the upper word is written
    // The 16-bit forms leave the rest of the register alone: 66 0F 00 C8.
    EXPECT_EQ(run({0x66, 0x0F, 0x00, 0xC8}).gpr.get32(0), 0xEEEE0040u);
    EXPECT_EQ(run({0x66, 0x0F, 0x01, 0xE0}).gpr.get32(0), 0xEEEE0033u);
}

TEST_P(DescriptorTableStoreTest, MemoryFormsStoreSixteenBits) {
    struct Case { std::vector<u8> code; u16 value; };
    for (const Case& c : {Case{{0x0F, 0x00, 0x03}, 0x0000},     // sldt [rbx]
                          Case{{0x0F, 0x00, 0x0B}, 0x0040},     // str  [rbx]
                          Case{{0x0F, 0x01, 0x23}, 0x0033}}) {  // smsw [rbx]
        for (u32 i = 0; i < 32; ++i) ASSERT_TRUE(m_memory->write_u8(kData + i, 0xEE));
        run(c.code);
        EXPECT_EQ(m_memory->read_u16(kData).value(), c.value);
        EXPECT_EQ(m_memory->read_u8(kData + 2).value(), 0xEEu);
    }
}

INSTANTIATE_TEST_SUITE_P(Modes, DescriptorTableStoreTest, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

}  // namespace
