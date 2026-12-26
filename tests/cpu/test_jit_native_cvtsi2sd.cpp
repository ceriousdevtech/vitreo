// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// VITREO_JIT_NATIVE_CVTSI2SD: x64 CVTSI2SD xmm, r/m32 / r/m64 lowered to
// SCVTF instead of the C++ helper must match the interpreter -- the low
// qword under every MXCSR.RC, the kept high qword, MXCSR's sticky bits --
// whether or not the destination is in the XMM register cache.

#include "jit_parity_64_fixture.hpp"

namespace {

class JitNativeCvtsi2sd : public JitParity64Test {
protected:
    void SetUp() override {
        // Read when SetUp constructs the JitCompiler.
        m_switch = std::make_unique<ScopedEnvironmentVariable>(
            "VITREO_JIT_NATIVE_CVTSI2SD", "1");
        JitParity64Test::SetUp();
    }
    void TearDown() override {
        JitParity64Test::TearDown();
        m_switch.reset();
    }
    /// A fresh GuestMemory and JitCompiler: one guest address compiled once
    /// per case, never past the rewrite limit that routes it to the
    /// interpreter.
    void fresh() {
        m_jit.reset();
        m_memory.reset();
        m_tracked_regions.clear();
        JitParity64Test::SetUp();
    }
    std::unique_ptr<ScopedEnvironmentVariable> m_switch;
};

const u64 kValues[] = {
    static_cast<u64>(static_cast<i64>(-42)),
    (u64{1} << 53) + 1,               // inexact: rounds per RC
    0x7FFFFFFFFFFFFC01ull,            // inexact near INT64_MAX
    0x8000000000000000ull,            // INT64_MIN, exact
    0xFFFFFFFF80000001ull,            // r32 view: INT32_MIN + 1
    0x00000000DEADBEEFull,            // r32 view: negative i32
};

void seed(CpuState& cpu, u64 value, u32 rc) {
    cpu.gpr.set64(RCX, value);
    cpu.gpr.set64(RBX, 0x20000);
    cpu.sse.mxcsr = 0x1F80u | (rc << 13);
    cpu.sse.xmm[0].u64_[0] = 0xAAAAAAAAAAAAAAAAull;
    cpu.sse.xmm[0].u64_[1] = 0xBBBBBBBBBBBBBBBBull;
    cpu.sse.xmm[1].f64_[0] = 0.25;
    cpu.sse.xmm[1].f64_[1] = 8.0;
    cpu.sse.xmm[9].u64_[0] = 0x1111111111111111ull;
    cpu.sse.xmm[9].u64_[1] = 0x2222222222222222ull;
}

}  // namespace

TEST_F(JitNativeCvtsi2sd, RegisterSourcesUncachedDestination) {
    for (u32 rc = 0; rc < 4; ++rc) {
        for (u64 v : kValues) {
            SCOPED_TRACE(::testing::Message() << "rc=" << rc << " v=0x" << std::hex << v);
            fresh();
            // CVTSI2SD XMM0, RCX ; CVTSI2SD XMM9, ECX
            check_native_parity({0xF2, 0x48, 0x0F, 0x2A, 0xC1,
                                 0xF2, 0x44, 0x0F, 0x2A, 0xC9},
                                [&](CpuState& cpu) { seed(cpu, v, rc); },
                                true, true);
        }
    }
}

TEST_F(JitNativeCvtsi2sd, CachedDestinationKeepsHighQwordAndFeedsTheNextOp) {
    for (u32 rc = 0; rc < 4; ++rc) {
        for (u64 v : kValues) {
            SCOPED_TRACE(::testing::Message() << "rc=" << rc << " v=0x" << std::hex << v);
            fresh();
            // ADDPD XMM0, XMM1 (caches XMM0) ; CVTSI2SD XMM0, RCX ;
            // ADDPD XMM0, XMM1 ; CVTSI2SD XMM0, ECX ; MULPD XMM0, XMM1
            check_native_parity({0x66, 0x0F, 0x58, 0xC1,
                                 0xF2, 0x48, 0x0F, 0x2A, 0xC1,
                                 0x66, 0x0F, 0x58, 0xC1,
                                 0xF2, 0x0F, 0x2A, 0xC1,
                                 0x66, 0x0F, 0x59, 0xC1},
                                [&](CpuState& cpu) {
                                    seed(cpu, v, rc);
                                    cpu.sse.xmm[0].f64_[0] = 1.5;
                                    cpu.sse.xmm[0].f64_[1] = -3.0;
                                },
                                true, true);
        }
    }
}

TEST_F(JitNativeCvtsi2sd, MemorySources) {
    for (u32 rc = 0; rc < 4; ++rc) {
        for (u64 v : kValues) {
            SCOPED_TRACE(::testing::Message() << "rc=" << rc << " v=0x" << std::hex << v);
            fresh();
            map_tracked_region(0x20000, 0x1000);
            u8 bytes[8]; std::memcpy(bytes, &v, 8); ASSERT_TRUE(m_memory->write_bytes(0x20000, bytes, 8));
            // CVTSI2SD XMM0, QWORD [RBX] ; CVTSI2SD XMM9, DWORD [RBX]
            check_native_parity({0xF2, 0x48, 0x0F, 0x2A, 0x03,
                                 0xF2, 0x44, 0x0F, 0x2A, 0x0B},
                                [&](CpuState& cpu) { seed(cpu, v, rc); },
                                true, true);
        }
    }
}
