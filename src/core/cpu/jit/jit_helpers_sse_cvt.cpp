// SPDX-License-Identifier: LGPL-2.1-only

/// @file jit_helpers_sse_cvt.cpp
/// @brief MXCSR state and SSE conversion helpers called from JIT code.
///
/// Publishing and discarding the host's SSE sticky exceptions, the SSE
/// rounding-mode install, and CVTSI2SS from a 64-bit register.
///
/// Split out of jit_helpers.cpp. Closed in both directions, checked with
/// tools/architecture/plan_extraction.py before moving; the cut is open only
/// by the two promotions declared in jit_helpers_internal.hpp.

#include "jit_helpers.hpp"
#include "jit_helpers_internal.hpp"
#include "core/math/host_fenv.hpp"
#include "../sse_float_semantics.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>

namespace vitreo::cpu::jit {

// Publish the SSE class's pending sticky exception bits into MXCSR, for the
// points where the guest can observe it. The interpreter does the same thing
// inline in its STMXCSR/FXSAVE paths; both engines must agree, and both run on
// the same host FPU, so they agree by construction once each publishes.
extern "C" void jit_publish_mxcsr(CpuState* cpu) {
    cpu->sse.mxcsr |= math::harvest_sse_exceptions();
}

// LDMXCSR writes the sticky bits outright, so whatever the host accumulated
// for the SSE class beforehand is superseded.
extern "C" void jit_discard_mxcsr_exceptions(CpuState*) {
    math::discard_sse_exceptions();
}

extern "C" void jit_cvtsi2ss_r64(CpuState* cpu, u32 xmm_dst, u64 src) {
    // Intel SDM Vol. 2A, CVTSI2SS: convert signed integer to scalar single.
    // Only the destination's low 32 bits change; MXCSR rounding applies.
    // Default MXCSR (0x1F80) is round-to-nearest-even, matching C++ float cast
    // on IEEE hosts. EFLAGS unchanged.
    const float f = static_cast<float>(static_cast<i64>(src));
    u32 bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    cpu->sse.xmm[xmm_dst & 15].u32_[0] = bits;
}

extern "C" void jit_cvtsi2sd_r32(CpuState* cpu, u32 xmm_dst, u32 src) {
    // Intel SDM Vol. 2A, CVTSI2SD with a 32-bit source: convert signed
    // doubleword to scalar double in the low qword; high qword unchanged.
    const double d = static_cast<double>(static_cast<i32>(src));
    u64 bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    cpu->sse.xmm[xmm_dst & 15].u64_[0] = bits;
}

extern "C" void jit_cvtsi2sd_r64(CpuState* cpu, u32 xmm_dst, u64 src) {
    // Intel SDM Vol. 2A, CVTSI2SD with a 64-bit source: convert signed
    // quadword to scalar double in the low qword; high qword unchanged.
    const double d = static_cast<double>(static_cast<i64>(src));
    u64 bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    cpu->sse.xmm[xmm_dst & 15].u64_[0] = bits;
}

extern "C" void jit_sse_apply_rounding(CpuState* cpu) {
    math::apply_sse_rounding(cpu->sse.mxcsr);
    math::clear_sse_environment_dirty();
}

extern "C" void jit_sse_dirty_verify(CpuState* cpu, JitContext* ctx) {
    const u64 key = *ctx->installed_sse_environment;
    if (!sse_key_serves(key, cpu->sse.mxcsr)) {
        std::fprintf(stderr,
                     "[vitreo] VITREO_JIT_SSE_ENV_DIRTY_VERIFY: dirty byte clear but "
                     "SSE environment stale: key=%llx mxcsr=%x rip=%llx\n",
                     static_cast<unsigned long long>(key), cpu->sse.mxcsr,
                     static_cast<unsigned long long>(cpu->rip));
        std::abort();
    }
    math::apply_sse_rounding(cpu->sse.mxcsr);  // sticky bits only
    math::clear_sse_environment_dirty();
}

} // namespace vitreo::cpu::jit
