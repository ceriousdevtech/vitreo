// The linear64 permission and guard machinery of the Tier-0 memory
// lowering: the check-page test, the permission guard, the first-byte
// index and the checked scalar load/store.
//
// Split out of jit_memory_emit.cpp as pure code motion: every line below
// the includes is verbatim from that file, whose header has the history.

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>
#include "jit_compiler.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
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

// Guest permission re-validation on top of the linear64 reservation, shared by
// every linear64 emitter so the policy means one thing everywhere. Entered with
// the full 64-bit EA in X9 and the last touched byte in `last_arm`; clobbers
// X3/X4.
//
// Two shapes, selected by whether GuestMemory hardware-enforces protection
// inside the reservation (see GuestMemory::enable_linear_hardware_protection):
//
//  * HARDWARE (m_cfg.linear64_hw_protect). A 16 KiB host page whose 4 KiB guest
//    pages all agree carries exactly the guest's protection, so the access
//    needs no software check at all -- the page enforces it and linear_fault
//    turns the fault into STATUS_ACCESS_VIOLATION. Only a MIXED host page,
//    where no single host protection is right, still has to be checked, and
//    one byte load off the mixed map says which: four instructions, and only
//    the map's bytes are consulted rather than the whole slot table.
//    The protect-generation check disappears with it: there is no longer a
//    cached permission decision to go stale. mprotect under the region lock IS
//    the shootdown, and the mixed byte is published before the hardware is
//    relaxed and cleared only after it is tightened, so both transitions fail
//    closed.
//
//  * SOFTWARE (the legacy model, and any reservation without hardware
//    enforcement). The reservation carries only committed->RW, so it proves an
//    address is mapped and never that the guest may touch it. Every access
//    re-checks a read/write permission slot AND the protect generation:
//    eleven instructions plus an LDAR, on every load and every store.
void JitCompiler::emit_linear64_check_page_test(u8 first_arm, u8 last_arm,
                                                int width,
                                                usize& check_page_pos) {
    // The map base is pinned in REG_LINEAR64_CHECK_MAP, so this costs a UBFX
    // and a byte load -- no JitContext reload, and one fewer dependent load on
    // the address-computation chain of every access.
    //
    // The EA is already known to be inside the power-of-two reservation (the
    // caller's shift+CBNZ ran first), so the index cannot leave the map.
    const u8 index_width = static_cast<u8>(m_cfg.linear64_address_bits -
                                           kLinearHostPageShift);
    if (width > 1) {
        // The operand may straddle a host-page boundary.  Protection applies
        // to every byte of the x86 operand, so either endpoint being mixed
        // must take the helper. X8 is dead after the reservation bound test.
        emit(arm64::ubfx_x(4, first_arm,
                           static_cast<u8>(kLinearHostPageShift), index_width));
        emit(arm64::ldrb_reg(8, REG_LINEAR64_CHECK_MAP, 4));
    }
    emit(arm64::ubfx_x(4, last_arm,
                       static_cast<u8>(kLinearHostPageShift), index_width));
    emit(arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 4));
    if (width > 1) emit(arm64::orr_x(3, 3, 8));
    check_page_pos = m_code_buf.size();
    emit(0);
}
void JitCompiler::emit_linear64_permission_guard(bool is_store, u8 last_arm,
                                                 usize& protection_generation_pos,
                                                 usize& permission_below_pos,
                                                 usize& permission_above_pos) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    // Hardware protection makes the check byte the whole permission answer,
    // and the byte test is emitted by the caller either way (a store needs it
    // for kLinearCheckHoldsCode regardless of the protection model).
    if (m_cfg.linear64_hw_protect) return;
    if (!m_cfg.linear64_perm_guard) return;

    emit(arm64::ldr_x_uoff(3, REG_JIT_CTX,
                           JIT_CTX_OFF_PROTECT_SEQUENCE_LIVE >> 3));
    emit(arm64::ldar_x(3, 3));
    emit(arm64::ldr_x_uoff(4, REG_JIT_CTX,
                           JIT_CTX_OFF_PROTECT_SEQUENCE_SEEN >> 3));
    emit(arm64::subs_x(31, 3, 4));
    protection_generation_pos = m_code_buf.size();
    emit(0);

    emit(arm64::ubfx_x(4, 9, static_cast<u8>(X64_SLOT_GRANULE_SHIFT),
                       static_cast<u8>(X64_SLOT_INDEX_BITS)));
    emit(arm64::ldr_x_uoff(3, REG_JIT_CTX,
                           is_store ? (JIT_CTX_OFF_X64_WSLOTS >> 3)
                                    : (JIT_CTX_OFF_X64_RSLOTS >> 3)));
    emit(arm64::add_x_lsl(3, 3, 4, 5));
    emit(arm64::ldr_x_uoff(4, 3, 0));
    emit(arm64::subs_x(31, 9, 4));
    permission_below_pos = m_code_buf.size();
    emit(0);
    emit(arm64::ldr_x_uoff(4, 3, 1));
    emit(arm64::subs_x(31, last_arm, 4));
    permission_above_pos = m_code_buf.size();
    emit(0);
}
// The default linear64 scalar load: hardware-enforced protection, no entry
// proof. One CBNZ rejects both an EA outside the reservation and an access
// that crosses a 16 KiB host page, then the single page's check byte answers
// the remaining question (MixedRead). Exactness is unchanged from the
// separate tests it replaces:
//
//   * the reservation test may look at the FIRST byte only, because the
//     reservation ends on a host-page boundary (2^address_bits), so an access
//     that starts inside and ends outside necessarily crosses a host page and
//     is already rejected by the crossing bit;
//   * with no crossing, first and last byte share one host page, so that
//     page's byte is the whole software-protection answer.
//
// X3, X8 and X17 are the only scratches, so an EA in X4 (emit_compute_ea64's
// default scratch) is consumed in place rather than copied to X9; the stub
// copies it for the helper ABI. A compile-time-constant EA (RIP-relative,
// moffs, disp-only) decides the reservation and crossing tests statically:
// inside and not crossing keeps only the check-byte test, anything else
// branches straight to the checked helper.
// The map index for a guard that tests the access's FIRST byte. Under
// range-by-fault it is `LSR X3, Xea, #14`, unmasked, and no reservation test
// is emitted: the check map ends at the VA limit, so the LDRB that follows
// faults for every EA the reservation does not cover and the fault handler
// sends the site to its range variant (linear_fault.hpp). Otherwise it is the
// reservation test (LSR X8 + CBNZ X8 -> stub) and the masked index.
void JitCompiler::emit_linear64_first_byte_index(u8 ea, ColdMemStub& stub) {
    if (m_cfg.linear64_range_by_fault) {
        emit(arm64::lsr_x_imm(3, ea, static_cast<u8>(kLinearHostPageShift)));
        stub.range_variant = true;
        return;
    }
    const u8 bits = m_cfg.linear64_address_bits;
    emit(arm64::lsr_x_imm(8, ea, bits));
    stub.above_branch_pos = m_code_buf.size();
    emit(0);  // CBNZ X8, .stub
    emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                       static_cast<u8>(bits - kLinearHostPageShift)));
}

// ---- Granule guard (signed images) -----------------------------------------
// An image cannot backpatch a faulting access, so its scalar sites test inline.
// They used to test twice: a 16 KiB host-page crossing (with the reservation
// bound) before the check byte, then a 16-byte-granule crossing before the
// ordered access (emit_x64_tso_load/store). The second test implies the
// first: an access of at most 8 bytes inside one granule is inside one host
// page, and inside the reservation when its first byte is. So the fast path
// tests the granule (with the bound) once and runs the ordered access bare;
// every other case goes to a cold arm that re-asks the page question, the
// check byte, and performs the fenced plain access -- exactly the old
// crossing path. Three words fewer per access in the hot lines.
bool JitCompiler::linear64_granule_guard(bool image_guard, int width) const noexcept {
    return image_guard && width > 1 && width <= 8 && m_cfg.tso_mode != TsoMode::Off &&
           cold_arm_deferrable() &&
           switches::core_jit::jit_image_granule_guard.read_now();
}

// A compile-time-constant EA decides the granule statically: inside one
// 16-byte granule (the linear base is page aligned, so the host address is
// in one granule too) the ordered access needs no crossing test at all.
bool JitCompiler::const_in_granule(bool image_guard, bool have_const, u64 const_ea,
                                   int width) const noexcept {
    return image_guard && have_const && width > 1 && width <= 8 &&
           m_cfg.tso_mode != TsoMode::Off && (const_ea & 15) + static_cast<u64>(width) <= 16 &&
           switches::core_jit::jit_image_granule_guard.read_now();
}

bool JitCompiler::access_relaxed(bool image_guard) const noexcept {
    // Images only: arena sites bound a crossing by the ordered access's own
    // alignment fault, which a plain access does not raise.
    return image_guard && m_block_is_64bit && m_cfg.tso_mode != TsoMode::Off &&
           m_diagnostic_instruction_len != 0 &&
           switches::core_jit::jit_volatile_metadata.read_now() &&
           m_memory.volatile_metadata().relaxed(m_diagnostic_instruction_rip,
                                                m_diagnostic_instruction_len);
}

usize JitCompiler::emit_linear64_granule_head(u8 ea, int width, ColdMemStub& stub,
                                              bool& bit_test, u8 crossing_bit) {
    const u8 bits = m_cfg.linear64_address_bits;
    emit(arm64::add_x_imm(17, ea, static_cast<u32>(width - 1)));
    emit(arm64::eor_x(8, ea, 17));
    // Range by fault (JitConfig::linear64_range_by_fault): the reservation
    // test leaves the hot path too. The unmasked map index faults for every
    // EA the reservation does not cover, and the handler resumes this one
    // execution at the site's range variant -- an image site is never
    // rewritten (vitreo_jit_patch_tso_site), and only a wild guest pointer
    // pays the signal. Bit 4 alone then decides the granule: adding at most
    // 7 to the EA changes a bit at or above 4 only by carrying into bit 4,
    // so EA ^ last has bit 4 set exactly when the access crosses a 16-byte
    // granule, a wrapping EA included.
    bit_test = m_cfg.linear64_range_by_fault &&
               switches::core_jit::jit_image_range_fault.read_now();
    if (bit_test) {
        const usize branch = m_code_buf.size();
        emit(0);  // TBNZ X8, #crossing_bit, .granule_arm (defer_linear64_granule_arm)
        stub.above_branch_pos = branch;
        stub.range_proven = true;
        emit_linear64_first_byte_index(ea, stub);  // LSR X3, Xea, #14
        return branch;
    }
    emit(arm64::ubfx_x(8, 8, crossing_bit, 1));  // a granule (or page) crossing
    emit(arm64::orr_x_lsr(8, 8, ea, bits));   // or outside the reservation
    const usize branch = m_code_buf.size();
    emit(0);  // CBNZ X8, .granule_arm (defer_linear64_granule_arm)
    // The CBNZ names the access for precise-RIP attribution; the arm's own
    // page test is the branch the stub patches.
    stub.above_branch_pos = branch;
    stub.range_proven = true;
    emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                       static_cast<u8>(bits - kLinearHostPageShift)));
    return branch;
}

void JitCompiler::defer_linear64_granule_arm(usize to_arm, usize stub_index, u8 ea,
                                             u8 reg, bool is_store, int width,
                                             bool bit_test, u8 crossing_bit) {
    std::vector<ColdArmEntry> entries;
    entries.push_back({to_arm, [this, to_arm, bit_test, crossing_bit](i32 disp) {
        const usize to = to_arm + static_cast<usize>(disp / 4);
        return bit_test
                   ? arm64::tbnz(8, crossing_bit,
                                 cold_branch_disp(to_arm, to, 14, "granule arm"))
                   : arm64::cbnz_x(8, cold_branch_disp(to_arm, to, 19, "granule arm"));
    }});
    defer_cold_arm(std::move(entries), [=, this]() {
        const u8 bits = m_cfg.linear64_address_bits;
        // X17 still holds the last byte: the page and reservation question.
        emit(arm64::eor_x(8, ea, 17));
        emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
        emit(arm64::orr_x_lsr(8, 8, ea, bits));
        m_cold_mem_stubs[stub_index].host_page_cross_branch_pos = m_code_buf.size();
        emit(0);  // CBNZ X8, .stub
        emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                           static_cast<u8>(bits - kLinearHostPageShift)));
        emit(arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 3));
        m_cold_mem_stubs[stub_index].mixed_page_branch2_pos = m_code_buf.size();
        emit(0);  // TBNZ W3 / CBNZ X3, .stub (cold_mem_patch_branches)
        const u8 host = is_store ? 8 : 17;
        emit(arm64::add_x(host, REG_LINEAR_BASE, ea));
        // The fenced plain access of a granule crossing: the access
        // instruction's second precise-RIP interval.
        const usize start = m_code_buf.size();
        if (is_store) {
            emit(0xD5033BBFu);  // DMB ISH
            switch (width) {
                case 2: emit(arm64::strh_uoff(reg, host, 0)); break;
                case 8: emit(arm64::str_x_uoff(reg, host, 0)); break;
                default: emit(arm64::str_w_uoff(reg, host, 0)); break;
            }
        } else {
            switch (width) {
                case 2: emit(arm64::ldrh_uoff(reg, host, 0)); break;
                case 8: emit(arm64::ldr_x_uoff(reg, host, 0)); break;
                default: emit(arm64::ldr_w_uoff(reg, host, 0)); break;
            }
            emit(0xD5033BBFu);  // DMB ISH
        }
        u32 owner = 0;
        if (owning_insn(to_arm, owner)) {
            m_lean_variant_ranges.push_back({start, m_code_buf.size(), owner});
        }
    }, /*semantic_helper=*/false, /*calls_helper=*/false);
}

void JitCompiler::emit_linear64_load_checked(u8 dst_arm_reg, u8 addr_arm_reg,
                                             int width, u32 helper_off) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    u64 const_ea = 0;
    const bool have_const = take_const_ea(addr_arm_reg, const_ea);
    // A signed image cannot backpatch a faulting instruction. Use the
    // checked path before the ordered access, including the page bounds.
    const bool image_guard = image_emit_thread() &&
        switches::core_jit::jit_image_inline_tso.read_now();
    // Plain stack accesses cannot supply the alignment trap used by
    // first-byte-only sites. Check the entire span instead.
    const bool plain_stack = scalar_stack_plain();
    const bool ea_is_scratch =
        addr_arm_reg == 3 || addr_arm_reg == 8 || addr_arm_reg == 17;
    const u8 ea = ea_is_scratch ? u8{9} : addr_arm_reg;
    if (ea != addr_arm_reg) emit(arm64::mov_x(9, addr_arm_reg));

    const u8 bits = m_cfg.linear64_address_bits;
    const u8 index_width = static_cast<u8>(bits - kLinearHostPageShift);

    // The ordered access's alignment fault stands in for the crossing test
    // (linear_fault.hpp, kTsoCrossingVariantWords). Single bytes never cross.
    const bool crossing_by_fault = width > 1 && m_block_is_64bit &&
                                   m_cfg.tso_mode != TsoMode::Off &&
                                   m_cfg.tso_crossing_fault && !image_guard &&
                                   !plain_stack;
    const bool granule = !have_const && linear64_granule_guard(image_guard, width);
    usize granule_branch = static_cast<usize>(-1);
    bool granule_bit_test = false;
    // Both plain forms use register-offset addressing after proving
    // that the whole access fits in the checked host page.
    const bool relaxed = plain_stack || access_relaxed(image_guard);
    const u8 crossing_bit = relaxed ? static_cast<u8>(kLinearHostPageShift) : u8{4};

    ColdMemStub stub;
    stub.helper_off = helper_off;
    stub.width = width;
    stub.dst_arm = dst_arm_reg;
    stub.single_upper_branch = true;
    stub.addr_arm = ea;
    stub.spill_nzcv = m_flags.stub_spill_nzcv;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);

    if (have_const) {
        const u64 last = const_ea + static_cast<u64>(width - 1);
        const bool inside = (const_ea >> bits) == 0 && last >= const_ea &&
                            (last >> bits) == 0;
        const bool crosses = ((const_ea ^ last) >> kLinearHostPageShift) != 0;
        if (!inside || crosses) {
            // Decided at compile time: this access always needs the checked
            // helper (a high-DLL global, a page-straddling constant).
            const usize branch = m_code_buf.size();
            emit(0);  // B .stub
            stub.above_branch_pos = branch;
            stub.smc_branch_pos = branch;
            stub.range_proven = true;
            stub.return_pos = m_code_buf.size();
            push_cold_mem_stub(stub);
            m_esp_frame_live = false;
            return;
        }
        emit_mov_imm32(3, static_cast<u32>(const_ea >> kLinearHostPageShift));
    } else {
        if (width == 1 || crossing_by_fault) {
            // A crossing-by-fault site tests its FIRST byte only: an access
            // whose last byte leaves the page, or the reservation, crosses a
            // 16-byte granule and so never reaches memory from the fast path.
            emit_linear64_first_byte_index(ea, stub);
        } else if (granule) {
            granule_branch = emit_linear64_granule_head(ea, width, stub, granule_bit_test,
                                                        crossing_bit);
        } else {
            emit(arm64::add_x_imm(17, ea, static_cast<u32>(width - 1)));
            emit(arm64::eor_x(8, ea, 17));
            emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
            emit(arm64::orr_x_lsr(8, 8, ea, bits));
            stub.above_branch_pos = m_code_buf.size();
            emit(0);  // CBNZ X8, .stub
            emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                               index_width));
        }
    }
    emit(arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 3));
    const usize mixed_page_pos = m_code_buf.size();
    emit(0);  // TBNZ W3, #MixedRead, .stub
    stub.mixed_page_branch_pos = mixed_page_pos;
    if (have_const || stub.range_variant) {
        // No reservation branch exists; the check-byte branch names the
        // access for precise-RIP attribution.
        stub.above_branch_pos = mixed_page_pos;
        stub.range_proven = true;
    }

    if (relaxed) {
        // Unordered, so the register-offset form: no ADD. The guard above
        // proved one host page (or a byte access, which never crosses).
        switch (width) {
            case 1: emit(arm64::ldrb_reg(dst_arm_reg, REG_LINEAR_BASE, ea)); break;
            case 2: emit(arm64::ldrh_reg(dst_arm_reg, REG_LINEAR_BASE, ea)); break;
            case 8: emit(arm64::ldr_x_reg(dst_arm_reg, REG_LINEAR_BASE, ea)); break;
            default: emit(arm64::ldr_w_reg(dst_arm_reg, REG_LINEAR_BASE, ea)); break;
        }
    } else {
        emit(arm64::add_x(17, REG_LINEAR_BASE, ea));
        if (crossing_by_fault) {
            // The marker-free ordered site (linear_fault.hpp): exactly
            // [check-byte branch, ADD, ordered load], nothing between them.
            emit_acquire_load(dst_arm_reg, 17, width);
            stub.tso_crossing_variant = true;
        } else if (granule || const_in_granule(image_guard, have_const, const_ea, width)) {
            // Inside one 16-byte granule: the ordered load is single-copy atomic.
            emit_acquire_load(dst_arm_reg, 17, width);
        } else {
            emit_x64_tso_load(dst_arm_reg, 17, 8, width);
        }
    }

    stub.return_pos = m_code_buf.size();
    const usize stub_index = m_cold_mem_stubs.size();
    push_cold_mem_stub(stub);
    if (granule) {
        defer_linear64_granule_arm(granule_branch, stub_index, ea, dst_arm_reg,
                                   /*is_store=*/false, width, granule_bit_test,
                                   crossing_bit);
    }
    m_esp_frame_live = false;
}

// The default linear64 scalar store: the store twin of
// emit_linear64_load_checked. Same combined reservation/crossing CBNZ (exact
// for the same two reasons), then the single host page's whole check byte --
// a store asks every reason (MixedProt, HoldsCode, Watched), not just the
// read bit. A crossing store therefore always takes the helper, which is what
// lets one byte stand for both pages.
//
// Neither operand is copied on the hot path unless it sits in a guard scratch
// (X3, X8, X17) or, for the value, X4 (the non-patching TSO store's
// alignment scratch). The cold stub moves them into the helper ABI's X9 and
// kStoreValueAbi with a cycle-safe parallel move.
void JitCompiler::emit_linear64_store_checked(u8 src_arm_reg, u8 addr_arm_reg,
                                              int width, u32 helper_off) {
    AttrScope attr_scope(*this, EmitAttribution::MemFast);
    u64 const_ea = 0;
    const bool have_const = take_const_ea(addr_arm_reg, const_ea);
    const bool image_guard = image_emit_thread() &&
        switches::core_jit::jit_image_inline_tso.read_now();
    // Plain stack accesses cannot supply the alignment trap used by
    // first-byte-only sites. Check the entire span instead.
    const bool plain_stack = scalar_stack_plain();
    const auto guard_scratch = [](u8 r) {
        // Not X11: it is R8's home, and every NZCV transfer through it
        // preserves the pin (emit_nzcv_tmp_save), so a store of R8 or
        // through R8 uses it in place.
        return r == 3 || r == 8 || r == 17;
    };
    u8 ea = addr_arm_reg;
    u8 value = src_arm_reg;
    if (guard_scratch(ea) || guard_scratch(value) || value == 4) {
        // Copy both into the helper ABI registers, cycle-safe.
        if (addr_arm_reg == kStoreValueAbi && src_arm_reg == 9) {
            emit(arm64::mov_x(17, 9));
            emit(arm64::mov_x(9, kStoreValueAbi));
            emit(arm64::mov_x(kStoreValueAbi, 17));
        } else if (src_arm_reg == 9) {
            emit(arm64::mov_x(kStoreValueAbi, 9));
            if (addr_arm_reg != 9) emit(arm64::mov_x(9, addr_arm_reg));
        } else {
            if (addr_arm_reg != 9) emit(arm64::mov_x(9, addr_arm_reg));
            if (src_arm_reg != kStoreValueAbi) emit(arm64::mov_x(kStoreValueAbi, src_arm_reg));
        }
        ea = 9;
        value = kStoreValueAbi;
    }

    const u8 bits = m_cfg.linear64_address_bits;
    const u8 index_width = static_cast<u8>(bits - kLinearHostPageShift);

    const bool crossing_by_fault = width > 1 && m_block_is_64bit &&
                                   m_cfg.tso_mode != TsoMode::Off &&
                                   m_cfg.tso_crossing_fault && !image_guard &&
                                   !plain_stack;
    const bool granule = !have_const && linear64_granule_guard(image_guard, width);
    usize granule_branch = static_cast<usize>(-1);
    bool granule_bit_test = false;
    // Both plain forms use register-offset addressing after proving
    // that the whole access fits in the checked host page.
    const bool relaxed = plain_stack || access_relaxed(image_guard);
    const u8 crossing_bit = relaxed ? static_cast<u8>(kLinearHostPageShift) : u8{4};

    ColdMemStub stub;
    stub.helper_off = helper_off;
    stub.width = width;
    stub.store_arm = value;
    stub.addr_arm = ea;
    stub.is_store = true;
    stub.single_upper_branch = true;
    stub.spill_nzcv = m_flags.stub_spill_nzcv;
    stub.restore_nzcv_on_raise = m_flags.nzcv_hold_depth != 0;
    stub.nzcv_kind_on_raise = nzcv_kind_byte(
        m_flags.nzcv != NzcvState::None ? m_flags.nzcv : m_flags.incoming_nzcv);

    if (have_const) {
        const u64 last = const_ea + static_cast<u64>(width - 1);
        const bool inside = (const_ea >> bits) == 0 && last >= const_ea &&
                            (last >> bits) == 0;
        const bool crosses = ((const_ea ^ last) >> kLinearHostPageShift) != 0;
        if (!inside || crosses) {
            const usize branch = m_code_buf.size();
            emit(0);  // B .stub
            stub.above_branch_pos = branch;
            stub.smc_branch_pos = branch;
            stub.range_proven = true;
            stub.return_pos = m_code_buf.size();
            push_cold_mem_stub(stub);
            m_esp_frame_live = false;
            return;
        }
        emit_mov_imm32(3, static_cast<u32>(const_ea >> kLinearHostPageShift));
    } else {
        if (width == 1 || crossing_by_fault) {
            emit_linear64_first_byte_index(ea, stub);
        } else if (granule) {
            granule_branch = emit_linear64_granule_head(ea, width, stub, granule_bit_test,
                                                        crossing_bit);
        } else {
            emit(arm64::add_x_imm(17, ea, static_cast<u32>(width - 1)));
            emit(arm64::eor_x(8, ea, 17));
            emit(arm64::ubfx_x(8, 8, static_cast<u8>(kLinearHostPageShift), 1));
            emit(arm64::orr_x_lsr(8, 8, ea, bits));
            stub.above_branch_pos = m_code_buf.size();
            emit(0);  // CBNZ X8, .stub
            emit(arm64::ubfx_x(3, ea, static_cast<u8>(kLinearHostPageShift),
                               index_width));
        }
    }
    emit(arm64::ldrb_reg(3, REG_LINEAR64_CHECK_MAP, 3));
    const usize check_pos = m_code_buf.size();
    emit(0);  // CBNZ X3, .stub (every reason applies to a store)
    stub.mixed_page_branch_pos = check_pos;
    if (have_const || stub.range_variant) {
        stub.above_branch_pos = check_pos;
        stub.range_proven = true;
    }

    if (relaxed) {
        // Unordered, register-offset (see the load twin).
        switch (width) {
            case 1: emit(arm64::strb_reg(value, REG_LINEAR_BASE, ea)); break;
            case 2: emit(arm64::strh_reg(value, REG_LINEAR_BASE, ea)); break;
            case 8: emit(arm64::str_x_reg(value, REG_LINEAR_BASE, ea)); break;
            default: emit(arm64::str_w_reg(value, REG_LINEAR_BASE, ea)); break;
        }
    } else {
        emit(arm64::add_x(8, REG_LINEAR_BASE, ea));
        if (crossing_by_fault) {
            // A release store that alignment-faults has not written anything,
            // so a crossing store is never partially performed (x86 performs
            // none of a faulting store).
            emit_release_store(value, 8, width);
            stub.tso_crossing_variant = true;
        } else if (granule || const_in_granule(image_guard, have_const, const_ea, width)) {
            // Inside one 16-byte granule: the release store is single-copy atomic.
            emit_release_store(value, 8, width);
        } else {
            emit_x64_tso_store(value, 8, 4, width);
        }
    }

    stub.return_pos = m_code_buf.size();
    const usize stub_index = m_cold_mem_stubs.size();
    push_cold_mem_stub(stub);
    if (granule) {
        defer_linear64_granule_arm(granule_branch, stub_index, ea, value,
                                   /*is_store=*/true, width, granule_bit_test,
                                   crossing_bit);
    }
    m_esp_frame_live = false;
}

}  // namespace vitreo::cpu::jit
