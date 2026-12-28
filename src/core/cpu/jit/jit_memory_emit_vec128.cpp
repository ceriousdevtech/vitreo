// 128-bit guest accesses of the Tier-0 memory lowering: the checked
// linear64 form, the linear64 load/store and the x64 region-cache
// load/store.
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

// The hardware-protected 128-bit access, guarded inline in the scalar shape
// (emit_linear64_load_checked): one CBNZ for "outside the reservation or crossing a 16 KiB host
// page", then the single host page's check byte, then the access. Ten words and no taken branch,
// where the shared out-of-line guard it replaced executed ~17 words across a BLR and a RET (that
// opt-in was removed). A mixed page takes the stub's sub-page entry, which still performs the
// direct access when every guest page it touches allows it. The EA stays where the lowering
// formed it unless that is a guard or stub scratch (X3/X8/X16/X17); the stub moves it to the
// helper ABI's X9.
//
// ONE access, not two 8-byte ones:
//  - Atomicity. A processor that enumerates AVX performs an aligned MOVAPS /
//    MOVDQA / VMOVAPS xmm as one atomic 16-byte access (Intel SDM Vol. 3A,
//    "Guaranteed Atomic Operations"). FEAT_LSE2, which every Apple core that
//    runs this code has, makes LDR/STR Q single-copy atomic when the 16 bytes
//    lie in one aligned 16-byte quantity (Arm ARM DDI 0487 B2.2.1.1). Two
//    LDAPR or two STLR are atomic per half only, so a reader could see half
//    of another thread's store.
//  - Ordering. A Q access has no acquire or release form in this ISA level.
//    TSO needs a load ordered before every later access: DMB after the LDR.
//    (DMB ISHLD would do. It measures the same on an M4 Pro.) It needs a store
//    ordered after every earlier access: vector_store_order. A store followed
//    by a load needs nothing, which is why no fence sits on the other side of
//    either.
void JitCompiler::emit_linear64_vec128_checked(u8 vec_reg, bool is_store,
                                               u8 addr_arm_reg, bool aligned16) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    u8 ea = addr_arm_reg;
    if (ea == 3 || ea == 8 || ea == 16 || ea == 17) {
        // MOV Xd,Xn -- never MOV Wd,Wn (jit64_ea_truncation_bug_family).
        emit(arm64::mov_x(9, ea));
        ea = 9;
    }
    const u8 bits = m_cfg.linear64_address_bits;
    const u8 index_width = static_cast<u8>(bits - kLinearHostPageShift);
    const VecStoreOrder order =
        is_store ? vector_store_order(aligned16) : VecStoreOrder::None;
    // The halves ask for a multiple of 16 of their own, behind the check byte.
    // Any other address goes to the arm, which asks about the page.
    const bool halves = order == VecStoreOrder::Halves;
    const bool one_page = aligned16 || halves;
    usize unaligned_branch = static_cast<usize>(-1);
    ColdMemStub stub;
    if (m_cfg.linear64_range_by_fault) {
        // A 16-byte-aligned EA cannot cross a host page; any other one tests
        // the crossing alone (the reservation is the map load's business).
        if (!one_page) {
            // UBFX + CBNZ, not TBNZ #14: the stub of a large block can sit
            // beyond TBNZ's +/-32 KiB (a browser child aborted on exactly that,
            // see WidenedLoadsUseLongRangeCrossingBranches); CBNZ reaches
            // +/-1 MiB.
            emit(arm64::add_x_imm(17, ea, 15));
            emit(arm64::eor_x(8, ea, 17));
            emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
            stub.host_page_cross_branch_pos = m_code_buf.size();
            emit(0);  // CBNZ X8, .stub
        }
        emit_linear64_first_byte_index(ea, stub);
    } else {
        if (one_page) {
            // A 16-byte-aligned EA below the reservation's end keeps all 16
            // bytes inside it and inside one host page.
            emit(arm64::lsr_x_imm(8, ea, bits));
        } else {
            emit(arm64::add_x_imm(17, ea, 15));
            emit(arm64::eor_x(8, ea, 17));
            emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
            emit(arm64::orr_x_lsr(8, 8, ea, bits));
        }
        stub.above_branch_pos = m_code_buf.size();
        emit(0);  // CBNZ X8, .stub
        emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                           index_width));
    }
    emit(arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 3));
    const usize mixed_page_pos = m_code_buf.size();
    emit(0);  // TBNZ W3, #MixedRead (load) / CBNZ X3 (store), .stub
    if (halves) {
        stub.last_byte_untested = true;
        emit(arm64::ubfx_x(8, ea, 0, 4));
        unaligned_branch = m_code_buf.size();
        emit(0);  // CBNZ X8, .arm
    }
    if (halves || order == VecStoreOrder::Rmw) {
        emit(arm64::add_x(17, REG_LINEAR_BASE, ea));
        emit_vector_store_x17(vec_reg, order);
    } else if (is_store) {
        if (order == VecStoreOrder::Fence) emit_vector_tso_fence();
        emit(arm64::str_q_reg(vec_reg, REG_LINEAR_BASE, ea));
    } else {
        emit(arm64::ldr_q_reg(vec_reg, REG_LINEAR_BASE, ea));
        if (vector_access_fenced(false)) emit_vector_tso_fence();
    }
    stub.mixed_page_branch_pos = mixed_page_pos;
    if (stub.range_variant) {
        stub.above_branch_pos = stub.mixed_page_branch_pos;  // names the access
        stub.range_proven = true;
    }
    stub.return_pos = m_code_buf.size();
    stub.helper_off = is_store ? JIT_CTX_OFF_WRITE64 : JIT_CTX_OFF_READ64;
    stub.width = 16;
    stub.dst_arm = vec_reg;
    stub.is_store = is_store;
    stub.is_vec128 = true;
    stub.single_upper_branch = true;
    stub.addr_arm = ea;
    // The path above never writes NZCV; the helper call does. A load saves a
    // claim made in this block there (the rule of emit_linear64_load), unless
    // the lowering already saved it around itself. Store callers say so.
    const bool load_claim =
        !is_store && m_flags.nzcv_hold_depth == 0 &&
        (m_flags.hold_nzcv || m_flags.nzcv != NzcvState::None ||
         m_flags.incoming_nzcv != NzcvState::None);
    stub.spill_nzcv = m_flags.stub_spill_nzcv || load_claim;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);
    push_cold_mem_stub(stub);
    if (unaligned_branch != static_cast<usize>(-1)) {
        defer_unaligned_store128_arm(unaligned_branch, m_cold_mem_stubs.size() - 1,
                                     ea, vec_reg);
    }
    m_esp_frame_live = false;
}

// How a 16-byte store takes its place behind every earlier guest access.
//
// DMB ISH ; STR Q does it for any address, and waits until the plain stores
// before it have left the store buffer, each a cache miss of its own. A guest's
// copy loop is a run of them: 40 to 90 ns for every 64 bytes past the L1 cache
// on an M4 Pro, where the two forms below take 5 to 6. (Every kind of DMB does
// that.)
//
//  - Halves is two STLR, each behind every earlier access. Another processor
//    may see the first without the second, which MOVUPS, MOVUPD and MOVDQU
//    allow: Intel SDM Vol. 3A "Guaranteed Atomic Operations" promises 16
//    atomic bytes for the aligned moves alone, and lets the others be several
//    accesses of which some have completed when one faults. (An STLR of one
//    half and then the STR Q would write that half twice, the second time over
//    what another processor had answered to the first.)
//  - Rmw is one STR Q, for the moves that are atomic, behind an STADDL that
//    adds zero to its low eight bytes, which nobody can see. Every earlier
//    access is ordered before the release write, and that before a later write
//    to the same location (Arm ARM DDI 0487 B2.3, "Barrier-ordered-before" and
//    "Locally-ordered-before"); STR Q at a multiple of 16 is one single-copy
//    atomic write (FEAT_LSE2), so what orders any of its bytes orders them all.
//    It costs more than the fence where every line is in the L1 cache already
//    (1.3 times), so only a loop of the optimizing tier has it. The stencil
//    tier's loops store each loaded register to CpuState, and with those stores
//    in between the fence never took more than 6 ns; nor did it with 32-byte
//    accesses, which keep it.
JitCompiler::VecStoreOrder JitCompiler::vector_store_order(bool aligned16) const noexcept {
    if (!tso_vector() || !vector_access_fenced(true)) return VecStoreOrder::None;
    if (!m_linear_base_pinned) return VecStoreOrder::Fence;
    if (!aligned16) {
        return m_vec_store_splits ? VecStoreOrder::Halves : VecStoreOrder::Fence;
    }
    // Memory that takes no atomic access (write-combined GPU memory) turns the
    // STADDL into a DMB on its first fault; a signed image cannot be rewritten.
    return m_ir_emit_active && m_vec_store_in_loop && !image_emit_thread()
               ? VecStoreOrder::Rmw : VecStoreOrder::Fence;
}

void JitCompiler::emit_vector_store_x17(u8 vec_reg, VecStoreOrder order) {
    switch (order) {
    case VecStoreOrder::None: break;
    case VecStoreOrder::Fence: emit_vector_tso_fence(); break;
    case VecStoreOrder::Halves:
        emit(arm64::fmov_x_from_d(8, vec_reg));
        emit(arm64::stlr_x(8, 17));
        emit(arm64::umov_x_d(8, vec_reg, 1));
        emit(arm64::add_x_imm(17, 17, 8));
        emit(arm64::stlr_x(8, 17));
        return;
    case VecStoreOrder::Rmw: emit(arm64::staddl_zero_x(17)); break;
    }
    emit(arm64::str_q_uoff(vec_reg, 17, 0));
}

void JitCompiler::defer_unaligned_store128_arm(usize to_arm, usize stub_index,
                                               u8 ea, u8 vec_reg) {
    std::vector<ColdArmEntry> entries;
    entries.push_back({to_arm, [this, to_arm](i32 disp) {
        const usize to = to_arm + static_cast<usize>(disp / 4);
        return arm64::cbnz_x(8, cold_branch_disp(to_arm, to, 19, "unaligned store arm"));
    }});
    defer_cold_arm(std::move(entries), [=, this]() {
        emit(arm64::add_x_imm(17, ea, 15));
        emit(arm64::eor_x(8, ea, 17));
        emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
        m_cold_mem_stubs[stub_index].host_page_cross_branch_pos = m_code_buf.size();
        emit(0);  // CBNZ X8, .stub
        const usize start = m_code_buf.size();
        emit(arm64::add_x(17, REG_LINEAR_BASE, ea));
        // A multiple of 8 can still take the halves.
        emit(arm64::ubfx_x(8, ea, 0, 3));
        const usize odd = m_code_buf.size();
        emit(0);
        emit_vector_store_x17(vec_reg, VecStoreOrder::Halves);
        const usize done = m_code_buf.size();
        emit(0);
        m_code_buf[odd] = arm64::cbnz_x(8, static_cast<i32>(m_code_buf.size() - odd) * 4);
        emit_vector_store_x17(vec_reg, VecStoreOrder::Fence);
        m_code_buf[done] = arm64::b_imm(static_cast<i32>(m_code_buf.size() - done) * 4);
        // The access instruction's second precise-RIP interval.
        u32 owner = 0;
        if (owning_insn(to_arm, owner)) {
            m_lean_variant_ranges.push_back({start, m_code_buf.size(), owner});
        }
    }, /*semantic_helper=*/false, /*calls_helper=*/false);
}

// A non-temporal store is not ordered with other stores on x86 (Intel SDM
// Vol. 3A 9.2.2), and the loads before it are already ordered by their own
// acquire/fence; SFENCE, MFENCE, a locked instruction and every plain store
// after it order it where the guest needs it. A C library copies large blocks
// with such stores, 1.45 times as fast without the fence. VITREO_JIT_TSO_VECTOR_STACK=0: an RSP-based access is treated
// as thread-private (policy probe).
bool JitCompiler::vector_access_fenced(bool is_store) const noexcept {
    return !(m_last_ea_stack && !m_cfg.tso_vector_stack) &&
           !(is_store && m_vec_nontemporal && m_cfg.tso_vector_nt);
}

// 128-bit guest-base load. Same contract as emit_linear64_load, widened to the
// 16 bytes an SSE/AVX lane touches: validate the LAST byte (addr+15) so an
// access straddling the top of the reservation cannot reach host memory, then
// one LDR Q off the pinned base. An out-of-window or wrapping address takes the
// shared vec128 cold stub, which splits into two checked 8-byte helper calls.
void JitCompiler::emit_linear64_load128(u8 vec_reg, u8 addr_arm_reg,
                                        bool aligned16) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    diagnostics::perf_add_linear_mem_emit(true);

    if (emit_direct_access128(vec_reg, addr_arm_reg, /*store=*/false, aligned16)) return;
    if (emit_stack_window_access(vec_reg, addr_arm_reg, 16, false)) return;
    if (m_cfg.linear64_hw_protect) {
        emit_linear64_vec128_checked(vec_reg, false, addr_arm_reg, aligned16);
        return;
    }
    // MOV Xd,Xn -- never MOV Wd,Wn. Narrowing the EA here is the recorded
    // jit64_ea_truncation_bug_family shape, silent below 4 GiB.
    emit(arm64::mov_x(9, addr_arm_reg));
    // Software-protection model only from here: hardware protection always
    // takes emit_linear64_vec128_checked above.
    // See emit_linear64_load: ORR of both ends replaces the carry check and
    // leaves NZCV untouched.
    const usize overflow_pos = static_cast<usize>(-1);
    emit(arm64::add_x_imm(17, 9, 15));
    emit(arm64::orr_x(8, 9, 17));
    emit(arm64::lsr_x_imm(8, 8, m_cfg.linear64_address_bits));
    const usize outside_pos = m_code_buf.size();
    emit(0);

    usize protection_generation_pos = static_cast<usize>(-1);
    usize permission_below_pos = static_cast<usize>(-1);
    usize permission_above_pos = static_cast<usize>(-1);
    usize mixed_page_pos = static_cast<usize>(-1);
    emit_linear64_permission_guard(false, 17, protection_generation_pos,
                                   permission_below_pos, permission_above_pos);

    emit(arm64::ldr_q_reg(vec_reg, REG_LINEAR_BASE, 9));
    emit_vector_tso_fence();

    ColdMemStub stub;
    stub.above_branch_pos = outside_pos;
    stub.return_pos = m_code_buf.size();
    stub.helper_off = JIT_CTX_OFF_READ64;
    stub.width = 16;
    stub.dst_arm = vec_reg;
    stub.is_store = false;
    stub.is_vec128 = true;
    stub.single_upper_branch = true;
    stub.overflow_branch_pos = overflow_pos;
    stub.permission_below_branch_pos = permission_below_pos;
    stub.permission_above_branch_pos = permission_above_pos;
    stub.protection_generation_branch_pos = protection_generation_pos;
    stub.mixed_page_branch_pos = mixed_page_pos;
    stub.spill_nzcv = m_flags.stub_spill_nzcv;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);
    push_cold_mem_stub(stub);
    m_esp_frame_live = false;
}
// 128-bit guest-base store. Carries the same write-watch and SMC obligations as
// emit_linear64_store: an active MEM_WRITE_WATCH allocation or an address
// intersecting the compiled-code envelope takes the checked helper, which is
// the only path that records the full 64-bit guest address.
void JitCompiler::emit_linear64_store128(u8 vec_reg, u8 addr_arm_reg,
                                         bool aligned16) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    diagnostics::perf_add_linear_mem_emit(true);

    // The value stays in vec_reg -- nothing below touches the vector file --
    // so only the address needs staging into X9 for the cold stub.
    if (emit_direct_access128(vec_reg, addr_arm_reg, /*store=*/true, aligned16)) return;
    if (emit_stack_window_access(vec_reg, addr_arm_reg, 16, true, aligned16)) return;
    if (m_cfg.linear64_hw_protect) {
        emit_linear64_vec128_checked(vec_reg, true, addr_arm_reg, aligned16);
        return;
    }
    emit(arm64::mov_x(9, addr_arm_reg));
    // See emit_linear64_load: ORR of both ends replaces the carry check and
    // leaves NZCV untouched.
    const usize overflow_pos = static_cast<usize>(-1);
    emit(arm64::add_x_imm(17, 9, 15));
    emit(arm64::orr_x(8, 9, 17));
    emit(arm64::lsr_x_imm(8, 8, m_cfg.linear64_address_bits));
    const usize outside_pos = m_code_buf.size();
    emit(0);

    usize protection_generation_pos = static_cast<usize>(-1);
    usize permission_below_pos = static_cast<usize>(-1);
    usize permission_above_pos = static_cast<usize>(-1);
    usize mixed_page_pos = static_cast<usize>(-1);
    // kLinearCheckHoldsCode carries the SMC obligation the two acquire-loaded
    // code-span compares used to carry here; see emit_linear64_store.
    emit_linear64_check_page_test(9, 17, 16, mixed_page_pos);
    emit_linear64_permission_guard(true, 17, protection_generation_pos,
                                   permission_below_pos, permission_above_pos);

    // See emit_linear64_store: the global write-watch probe is now
    // kLinearCheckWatched in the per-host-page check byte.
    const usize watch_pos = static_cast<usize>(-1);

    const usize smc_pos = static_cast<usize>(-1);
    emit_vector_tso_fence();
    emit(arm64::str_q_reg(vec_reg, REG_LINEAR_BASE, 9));

    ColdMemStub stub;
    stub.above_branch_pos = outside_pos;
    stub.return_pos = m_code_buf.size();
    stub.helper_off = JIT_CTX_OFF_WRITE64;
    stub.width = 16;
    stub.dst_arm = vec_reg;
    stub.is_store = true;
    stub.is_vec128 = true;
    stub.single_upper_branch = true;
    stub.overflow_branch_pos = overflow_pos;
    stub.permission_below_branch_pos = permission_below_pos;
    stub.permission_above_branch_pos = permission_above_pos;
    stub.protection_generation_branch_pos = protection_generation_pos;
    stub.mixed_page_branch_pos = mixed_page_pos;
    stub.spill_nzcv = m_flags.stub_spill_nzcv;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);
    stub.watch_branch_pos = watch_pos;
    stub.smc_branch_pos = smc_pos;
    push_cold_mem_stub(stub);
    m_esp_frame_live = false;
}

// 128-bit validated guest load. One region probe, one LDR Q. See the header
// for the contract; the shape deliberately mirrors emit_x64_region_load so the
// two stay reviewable side by side.
void JitCompiler::emit_x64_region_load128(u8 vec_reg, u8 addr_arm_reg) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    diagnostics::perf_add_linear_mem_emit(false);

    // X3 = &slots[(addr >> granule) & (count-1)], then bounds-check the entry.
    // MOV Xd,Xn -- never MOV Wd,Wn: narrowing here is the recorded
    // jit64_ea_truncation_bug_family shape, silent below 4 GiB.
    emit(arm64::mov_x(9, addr_arm_reg));
    emit(arm64::ubfx_x(4, 9, static_cast<u8>(X64_SLOT_GRANULE_SHIFT),
                       static_cast<u8>(X64_SLOT_INDEX_BITS)));
    emit(arm64::ldr_x_uoff(3, REG_JIT_CTX, JIT_CTX_OFF_X64_RSLOTS >> 3));
    emit(arm64::add_x_lsl(3, 3, 4, 5));
    emit(arm64::ldr_x_uoff(4, 3, 0));       // X4 = slot.base
    emit(arm64::subs_x(31, 9, 4));
    const usize below_pos = m_code_buf.size();
    emit(0);
    emit(arm64::ldr_x_uoff(8, 3, 1));       // X8 = slot.end
    // The LAST byte touched is addr+15. Comparing the first byte only would
    // let a 16-byte access run past `end` into an unrelated mapping.
    emit(arm64::add_x_imm(16, 9, 15));
    emit(arm64::subs_x(31, 16, 8));
    const usize above_pos = m_code_buf.size();
    emit(0);
    emit(arm64::sub_x(4, 9, 4));            // X4 = addr - base
    emit(arm64::ldr_x_uoff(3, 3, 2));       // X3 = slot.host
    emit(arm64::ldr_q_reg(vec_reg, 3, 4));  // the whole 16 bytes, once
    emit_vector_tso_fence();

    ColdMemStub stub;
    stub.below_branch_pos = below_pos;
    stub.above_branch_pos = above_pos;
    stub.return_pos = m_code_buf.size();
    stub.helper_off = JIT_CTX_OFF_READ64;
    stub.width = 16;
    stub.dst_arm = vec_reg;
    stub.is_store = false;
    stub.is_vec128 = true;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);
    push_cold_mem_stub(stub);
    m_esp_frame_live = false;
}
void JitCompiler::emit_x64_region_store128(u8 vec_reg, u8 addr_arm_reg) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    diagnostics::perf_add_linear_mem_emit(false);

    emit(arm64::mov_x(9, addr_arm_reg));
    emit(arm64::ubfx_x(17, 9, static_cast<u8>(X64_SLOT_GRANULE_SHIFT),
                       static_cast<u8>(X64_SLOT_INDEX_BITS)));
    emit(arm64::ldr_x_uoff(3, REG_JIT_CTX, JIT_CTX_OFF_X64_WSLOTS >> 3));
    emit(arm64::add_x_lsl(3, 3, 17, 5));
    emit(arm64::ldr_x_uoff(4, 3, 0));
    emit(arm64::subs_x(31, 9, 4));
    const usize below_pos = m_code_buf.size();
    emit(0);
    emit(arm64::ldr_x_uoff(8, 3, 1));
    emit(arm64::add_x_imm(17, 9, 15));
    emit(arm64::subs_x(31, 17, 8));
    const usize above_pos = m_code_buf.size();
    emit(0);
    emit(arm64::sub_x(4, 9, 4));
    emit(arm64::ldr_x_uoff(3, 3, 2));
    emit_vector_tso_fence();
    emit(arm64::str_q_reg(vec_reg, 3, 4));

    // Unlike the GPR store, the value is not parked in X10: it stays in
    // vec_reg, which no part of the probe touches. The cold stub therefore
    // reads it straight out of vec_reg.
    ColdMemStub stub;
    stub.below_branch_pos = below_pos;
    stub.above_branch_pos = above_pos;
    stub.return_pos = m_code_buf.size();
    stub.helper_off = JIT_CTX_OFF_WRITE64;
    stub.width = 16;
    stub.dst_arm = vec_reg;
    stub.is_store = true;
    stub.is_vec128 = true;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);
    push_cold_mem_stub(stub);
    m_esp_frame_live = false;
}

}  // namespace vitreo::cpu::jit
