// Cold bodies for 128/256-bit guest accesses whose probe missed, emitted
// by emit_flush_cold_mem_stubs (jit_memory_emit_cold_stubs.cpp).
//
// Split out of jit_memory_emit.cpp as pure code motion: every line below
// the includes is verbatim from that file, whose header has the history.

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>
#include "jit_compiler.hpp"
#include "jit_emit_internal.hpp"
#include "jit_symbol_map.hpp"
#include "ir/jit_ir.hpp"
#include "stencils.hpp"
#include "jit_coverage.hpp"
#include "jit_stats.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "flag_liveness.hpp"
#include "jit_helpers.hpp"
#include "idiom_detector.hpp"
#include "linear_fault.hpp"
#include "hot_block_dump.hpp"
#include "../../memory/jit_region_registry.hpp"
#include "../../memory/mem_watch.hpp"
#include "core/memory/write_watch_traps.hpp"
#include "core/base/perf_window.hpp"  // inlinable perf_window_active_fast()
#include <vitreo/diagnostics.hpp>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <pthread.h>
#include <libkern/OSCacheControl.h>

namespace vitreo::cpu::jit {

// Cold body for a 128-bit access whose region probe missed: one 16-byte span
// helper call, staged through SseState::jit_vec_scratch.
//
// NOTHING survives a helper call except memory: the helper clobbers every
// caller-saved GPR (X0-X18, X9 and the EA with them) and V0-V7, and every
// callee-saved register is already spoken for. So the value crosses the call
// in the scratch slot, and a single LDR Q lands a load in vec_reg.
void JitCompiler::emit_cold_mem_stub_vec128(const ColdMemStub& s) {
    emit_cold_mem_stub_vec128_half(s, s.dst_arm);
}

void JitCompiler::emit_cold_mem_stub_vec256(const ColdMemStub& s) {
    // X9 does not survive a helper call; X21 (REG_CALL_TMP) is callee-saved
    // and nothing of this instruction's hot path is live in it (the 256-bit
    // lowering parks nothing there, unlike the split form it replaces).
    // The value crosses the call in its CpuState slots; no V register is
    // live across it: see ColdMemStub.
    emit(arm64::mov_x(REG_CALL_TMP, 9));
    const auto emit_span_call = [&](u32 helper_off) {
        emit(arm64::mov_x(1, REG_CALL_TMP));
        emit_mov_imm32(2, s.vec_slot_lo);
        emit(arm64::add_x(2, REG_CPU_STATE, 2));
        emit_mov_imm32(3, s.vec_slot_hi);
        emit(arm64::add_x(3, REG_CPU_STATE, 3));
        emit(arm64::movz_x(4, 32, 0));
        emit(arm64::mov_x(0, REG_JIT_CTX));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, helper_off >> 3));
        emit_memory_helper_blr();
        emit_exit_if_pending_raise(s.spill_nzcv || s.restore_nzcv_on_raise,
                                   s.nzcv_kind_on_raise);
    };
    if (s.is_store) {
        // Release: fence, then the store (the inline path's fence is behind
        // the stub's return; see the 128-bit form). ONE validated 32-byte
        // write (jit_mem_write_span): a store denied anywhere -- its second
        // host page, say -- must perform none of itself, which four 8-byte
        // helper writes cannot promise.
        emit_vector_tso_fence();
        emit_span_call(JIT_CTX_OFF_WRITE_SPAN);
        return;
    }
    // One validated 32-byte read (jit_mem_read_span): the slots change only
    // when every byte was readable.
    emit_span_call(JIT_CTX_OFF_READ_SPAN);
    // Acquire: fence after the guest loads; then the hot path's own
    // STR Q of dst_arm/dst_arm2 re-stores what is already in the slots.
    emit_vector_tso_fence();
    emit(arm64::ldr_q_uoff(s.dst_arm, REG_CPU_STATE, s.vec_slot_lo >> 4));
    emit(arm64::ldr_q_uoff(s.dst_arm2, REG_CPU_STATE, s.vec_slot_hi >> 4));
}

void JitCompiler::emit_cold_mem_stub_vec128_half(const ColdMemStub& s, u8 vreg) {
    const u32 scratch = jit_vec_scratch_off();
    // alignas(16) makes the offset a multiple of 16, which LDR/STR Q's scaled
    // immediate requires. Tripwire, not policy -- the offset is small, fixed
    // and checked once per emit.
    if ((scratch & 15u) != 0 || (scratch >> 4) >= 4096u) {
        std::fprintf(stderr,
                     "[jit] FATAL: jit_vec_scratch offset %u is misaligned or "
                     "outside the scaled load/store immediate range\n",
                     scratch);
        std::abort();
    }
    const u32 val_q = scratch >> 4;  // [scratch+0 .. +15], LDR/STR Q
    // fn(ctx, address, value, unused, 16). X9 still holds the address.
    const auto emit_span_call = [&](u32 helper_off) {
        emit(arm64::mov_x(1, 9));
        emit_mov_imm32(2, scratch);
        emit(arm64::add_x(2, REG_CPU_STATE, 2));
        emit(arm64::movz_x(3, 0, 0));
        emit(arm64::movz_x(4, 16, 0));
        emit(arm64::mov_x(0, REG_JIT_CTX));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, helper_off >> 3));
        emit_memory_helper_blr();
        emit_exit_if_pending_raise(s.spill_nzcv || s.restore_nzcv_on_raise,
                                   s.nzcv_kind_on_raise);
    };

    if (s.is_store) {
        // The inline path this stub replaces carries its own fence, and the
        // stub returns after it, so the ordering has to be re-established
        // here or a probe miss silently drops it. Release: fence, then store.
        emit_vector_tso_fence();
        // One STR Q stages the value; then one validated 16-byte write
        // (jit_mem_write_span). Two 8-byte helper writes performed the first
        // half of a store whose second half is denied -- x86 performs none
        // of a faulting store (Intel SDM Vol. 3A 6.15).
        emit(arm64::str_q_uoff(vreg, REG_CPU_STATE, val_q));
        emit_span_call(JIT_CTX_OFF_WRITE_SPAN);
        return;
    }

    // Load: ONE validated 16-byte read (jit_mem_read_span). Two 8-byte reads
    // reported the second half's address when another thread denied the page
    // between them.
    emit_span_call(JIT_CTX_OFF_READ_SPAN);
    // Acquire: the guest load has happened, so fence after it. Same reason as
    // the store side -- the return lands past the inline path's own fence.
    emit_vector_tso_fence();
    emit(arm64::ldr_q_uoff(vreg, REG_CPU_STATE, val_q));
}

}  // namespace vitreo::cpu::jit
