// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// JIT vs Interpreter parity tests -- 64-bit long mode: every immediate of the
// shuffles, blends and byte aligns whose NEON sequence depends on it, with the
// destination aliasing either source and with register and memory sources.
//
// Each block runs several of them in a row on overlapping registers, so a
// result kept in the JIT's XMM register cache is read by the next one.
// Semantics: Intel SDM Vol. 2, "PSHUFD", "SHUFPS", "SHUFPD", "PSHUFLW",
// "PSHUFHW", "PSHUFB", "PALIGNR", "BLENDPS", "BLENDPD", "PBLENDW".

#include "jit_parity_64_fixture.hpp"

#include <vector>

namespace {

constexpr GuestAddr kData = 0x40000;

void seed(CpuState& cpu) {
    for (int r = 0; r < 16; ++r) {
        for (int b = 0; b < 16; ++b) {
            cpu.sse.xmm[r].u8_[b] = static_cast<u8>(r * 0x10 + b);
            cpu.avx.ymm_high[r].u8_[b] = static_cast<u8>(0xC0 + r * 3 + b);
        }
    }
    cpu.gpr.set64(RAX, kData);
}

}  // namespace

class JitParity64ShuffleSequences : public JitParity64Test {
protected:
    void SetUp() override {
        JitParity64Test::SetUp();
        map_tracked_region(kData, 0x1000);
        u8 bytes[16];
        for (int i = 0; i < 16; ++i) bytes[i] = static_cast<u8>(0x81 + i * 13);
        ASSERT_TRUE(m_memory->write_bytes(kData, bytes, sizeof(bytes)));
    }

    /// Runs @p opcode (the bytes from the mandatory prefix up to ModRM) with
    /// every immediate below @p imms, 64 to a block: the JIT leaves an address
    /// whose code is rewritten eight times to the interpreter.
    void sweep(const std::vector<u8>& opcode, int imms) {
        ScopedEnvironmentVariable no_delegate("VITREO_JIT_NO_DELEGATE", "1");
        std::vector<u8> code;
        for (int imm = 0; imm < imms; ++imm) {
            const auto add = [&](u8 modrm) {
                code.insert(code.end(), opcode.begin(), opcode.end());
                code.push_back(modrm);
                code.push_back(static_cast<u8>(imm));
            };
            add(0xC1);  // xmm0, xmm1
            add(0xD2);  // xmm2, xmm2
            add(0xC8);  // xmm1, xmm0: both written above or read again
            add(0x18);  // xmm3, [rax]
            add(0xE3);  // xmm4, xmm3
            add(0x20);  // xmm4, [rax]: the destination is live
            if ((imm + 1) % 64 != 0 && imm + 1 != imms) continue;
            check_parity(code.data(), code.size(), seed, false, true, true);
            if (HasFailure()) {
                ADD_FAILURE() << "immediates up to " << imm;
                return;
            }
            code.clear();
        }
    }
};

TEST_F(JitParity64ShuffleSequences, Pshufd) { sweep({0x66, 0x0F, 0x70}, 256); }
TEST_F(JitParity64ShuffleSequences, Shufps) { sweep({0x0F, 0xC6}, 256); }
TEST_F(JitParity64ShuffleSequences, Shufpd) { sweep({0x66, 0x0F, 0xC6}, 8); }
TEST_F(JitParity64ShuffleSequences, Pshuflw) { sweep({0xF2, 0x0F, 0x70}, 256); }
TEST_F(JitParity64ShuffleSequences, Pshufhw) { sweep({0xF3, 0x0F, 0x70}, 256); }
TEST_F(JitParity64ShuffleSequences, Palignr) { sweep({0x66, 0x0F, 0x3A, 0x0F}, 36); }
TEST_F(JitParity64ShuffleSequences, Blendps) { sweep({0x66, 0x0F, 0x3A, 0x0C}, 32); }
TEST_F(JitParity64ShuffleSequences, Blendpd) { sweep({0x66, 0x0F, 0x3A, 0x0D}, 8); }
TEST_F(JitParity64ShuffleSequences, Pblendw) { sweep({0x66, 0x0F, 0x3A, 0x0E}, 256); }

TEST_F(JitParity64ShuffleSequences, PshufbRegisterMemoryAndAliases) {
    // pshufb xmm0,xmm1; xmm2,xmm2; xmm1,xmm0; xmm3,[rax]; xmm3,xmm3
    check_native_parity({0x66, 0x0F, 0x38, 0x00, 0xC1, 0x66, 0x0F, 0x38, 0x00, 0xD2,
                         0x66, 0x0F, 0x38, 0x00, 0xC8, 0x66, 0x0F, 0x38, 0x00, 0x18,
                         0x66, 0x0F, 0x38, 0x00, 0xDB},
                        seed, false, true);
}
