// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_memory_emit_direct.cpp
/// @brief Guest accesses at the guest address itself (direct_access.hpp).
///
///     LDAPUR | STLUR  Rt, [Xbase, #disp]
///
/// THE CHECK is the hardware's. The view this address lies in has the guest's
/// protection, and nothing on pages whose stores Vitreo has to see (translated
/// code, a write watch) or whose 4 KiB pages differ. A refused access has done
/// nothing; its site gets a checked variant then (linear_fault_direct.cpp). So
/// there is no cold side to lay down here and nothing to record: a site costs
/// its one word.
///
/// THE ADDRESS is the finished one, or its base register and displacement when
/// the word before formed it from them. A displacement the access has no field
/// for keeps its ADD; the next accesses near it use that sum.
///
/// ORDERING is that of the checked access: the RCpc acquire and the release
/// for scalars, vector_store_order for vectors.
///
/// "A STORE THAT FAULTS HAS WRITTEN NOTHING" holds for one register of any
/// width, wherever it lies: the hardware asks about both pages first. It does
/// not hold for a pair of Q registers across two pages, nor for a store made
/// of two halves on two pages. Those two ask about the page themselves.

#include "direct_access.hpp"
#include "jit_compiler.hpp"
#include "jit_compile_internal.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_memory_emit_internal.hpp"
#include "core_jit_switches.hpp"

#include <vector>

namespace vitreo::cpu::jit {

namespace {

constexpr u32 kNop = 0xD503201Fu;

/// MOVZ, MOVN or MOVK, or ORR Rd, ZR, #imm: a word of a constant.
[[nodiscard]] constexpr bool is_constant_word(u32 w) noexcept {
    return (w & 0x1F800000u) == 0x12800000u || (w & 0x7F8003E0u) == 0x320003E0u;
}
[[nodiscard]] constexpr bool unscaled(i32 d) noexcept { return d >= -256 && d <= 255; }

/// Whether the access has a field for @p disp.
[[nodiscard]] constexpr bool reaches(i32 disp, int width) noexcept {
    switch (width) {
    case 32: return (disp & 15) == 0 && disp >= -1024 && disp <= 1008;
    case 16: return unscaled(disp) || (disp >= 0 && (disp & 15) == 0 && disp <= 65520);
    default: return unscaled(disp);
    }
}

/// LDR/STR or LDUR/STUR of one Q register.
[[nodiscard]] constexpr u32 q_access(bool store, u8 v, u8 base, i32 disp) noexcept {
    if (disp >= 0 && (disp & 15) == 0) {
        const u32 by = static_cast<u32>(disp) >> 4;
        return store ? arm64::str_q_uoff(v, base, by) : arm64::ldr_q_uoff(v, base, by);
    }
    return (store ? 0x3C800000u : 0x3CC00000u) | ((static_cast<u32>(disp) & 0x1FFu) << 12) |
           (u32{base} << 5) | v;
}
static_assert(q_access(false, 2, 9, 32) == arm64::ldr_q_uoff(2, 9, 2));
static_assert(q_access(true, 2, 9, 8) == 0x3C808122u);  // STUR Q2, [X9, #8]
static_assert(decode_direct_access(q_access(true, 2, 9, -8)).disp == -8);

}  // namespace

bool JitCompiler::direct_access_possible() const noexcept {
    return direct_codegen() && m_block_is_64bit && m_cfg.linear64 &&
           m_cfg.linear64_hw_protect && m_linear_base_pinned &&
           m_cfg.tso_mode != TsoMode::Off && m_cfg.tso_crossing_fault &&
           m_cfg.tso_use_ldapr && have_lrcpc2() && !scalar_stack_plain() &&
           !m_store_ring_stores && !image_emit_thread() &&
           !switches::core_jit::jit_probe_scalar_plain.enabled();
}

// A constant address that is known not to be the view's, or whose access is
// known to cross 16 bytes: the checked form has decided such a one already.
// Only code of the executable itself counts on the part of the view that an
// executable without relocations has: the stored translation of a library is
// used by processes without that part, too.
bool JitCompiler::direct_refuses_constant(u8 addr, int width) const noexcept {
    if (!m_const_ea.valid || m_const_ea.reg != addr || m_const_ea.pos != m_code_buf.size()) {
        return false;
    }
    const u64 first = m_const_ea.value;
    const u64 last = first + static_cast<u64>(width - 1);
    const GuestAddr low = m_memory.linear_jit_view_low();
    return !m_memory.linear_jit_view_covers(first, last) ||
           (first < low && m_block_start_addr >= low) ||
           (width <= 8 && ((first ^ last) >> 4) != 0);
}

JitCompiler::DirectPlace JitCompiler::direct_place(u8 addr, int width, u8 store_value) {
    using namespace arm64;
    FieldAccessPlan& f = m_field;
    const usize first = m_insn_pos_count != 0 ? m_insn_arm_pos[m_insn_pos_count - 1] : 0;
    DirectPlace at{addr, 0};
    // `ADD | SUB Xaddr, Xbase, #imm` or `MOV Xaddr, Xbase` as the last word
    // before a store's constant.
    usize formed = m_code_buf.size();
    while (store_value != kNoStoreValue && formed > first && m_code_buf.size() - formed < 4 &&
           is_constant_word(m_code_buf[formed - 1]) &&
           (m_code_buf[formed - 1] & 31u) == store_value && store_value != addr) {
        --formed;
    }
    const bool constant = formed != m_code_buf.size();
    if (f.straight && formed > first && m_insn_pos_count < kMaxInsnArmPos) {
        const u32 word = m_code_buf[--formed];
        u8 from = static_cast<u8>((word >> 5) & 31u);
        i32 disp = 0;
        bool found = false;
        if ((word & 0xFFC0001Fu) == (0x91000000u | addr)) {
            disp = static_cast<i32>((word >> 10) & 0xFFFu);
            found = true;
        } else if ((word & 0xFFC0001Fu) == (0xD1000000u | addr)) {
            disp = -static_cast<i32>((word >> 10) & 0xFFFu);
            found = true;
        } else if (const u8 moved = static_cast<u8>((word >> 16) & 31u);
                   word == mov_x(addr, moved)) {
            from = moved;
            found = true;
        }
        // The base must still be there: an ADD onto itself may only go
        // altogether, and a store's constant may have replaced it.
        found = found && direct_access_base(from) && !(constant && from == store_value) &&
                (f.only_use || from != addr);
        if (found) {
            const auto& note = f.note;
            // (The word at `formed` does not count: it goes if the note is used.)
            const auto kept = [&](u8 reg) {
                for (usize i = note.pos; i < m_code_buf.size(); ++i) {
                    if (i != formed && word_may_write(m_code_buf[i], reg)) return false;
                }
                return true;
            };
            const bool near_sum = note.valid && note.base == from &&
                                  direct_access_base(note.address) &&
                                  !(constant && note.address == store_value) &&
                                  reaches(disp - note.disp, width) &&
                                  kept(from) && kept(note.address);
            if (reaches(disp, width)) {
                at = {from, disp};
            } else if (near_sum && f.only_use) {
                at = {note.address, disp - note.disp};
            } else {
                // The sum stays, for this access and those near it.
                if (from != addr) f.note = {true, addr, from, disp, m_code_buf.size()};
                found = false;
            }
            if (found && f.only_use) {
                m_code_buf.erase(m_code_buf.begin() + static_cast<std::ptrdiff_t>(formed));
                // Nothing has moved but the constant, which no note is about.
                if (f.note.valid && f.note.pos > formed) --f.note.pos;
            }
        }
    }
    if (!direct_access_base(at.base)) {
        const u8 to = store_value != 16 ? u8{16} : u8{8};
        emit(mov_x(to, at.base));
        at.base = to;
    }
    return at;
}

bool JitCompiler::emit_direct_access(u8 value, u8 addr, int width, bool store) {
    if (!direct_access_possible() || direct_refuses_constant(addr, width)) return false;
    const DirectPlace at = direct_place(addr, width, store ? value : kNoStoreValue);
    emit(arm64::ordered_unscaled(store, value, at.base, at.disp, width));
    m_const_ea.valid = false;
    return true;
}

bool JitCompiler::emit_direct_access128(u8 vec, u8 addr, bool store, bool aligned16) {
    using namespace arm64;
    if (!direct_access_possible() || direct_refuses_constant(addr, 16)) return false;
    const VecStoreOrder order = store ? vector_store_order(aligned16) : VecStoreOrder::None;
    if (order == VecStoreOrder::Rmw) {
        // STADDL has no displacement, and it has to be the store's own bytes.
        u8 base = addr;
        if (!direct_access_base(base)) emit(mov_x(base = 16, addr));
        emit(staddl_zero_x(base));
        emit(q_access(true, vec, base, 0));
        m_const_ea.valid = false;
        return true;
    }
    const DirectPlace at = direct_place(addr, 16, kNoStoreValue);
    m_const_ea.valid = false;
    if (!store) {
        emit(q_access(false, vec, at.base, at.disp));
        if (vector_access_fenced(false)) emit_vector_tso_fence();
        return true;
    }
    if (order != VecStoreOrder::Halves || !unscaled(at.disp) || !unscaled(at.disp + 8) ||
        (at.disp & 15) != 0) {
        if (order != VecStoreOrder::None) emit_vector_tso_fence();
        emit(q_access(true, vec, at.base, at.disp));
        return true;
    }
    // A multiple of 16 has both halves on one page. The displacement is one,
    // so the base says it.
    const auto halves = [this, vec, at] {
        emit(fmov_x_from_d(8, vec));
        emit(ordered_unscaled(true, 8, at.base, at.disp, 8));
        emit(umov_x_d(8, vec, 1));
        emit(ordered_unscaled(true, 8, at.base, at.disp + 8, 8));
    };
    emit(ubfx_x(8, at.base, 0, 4));
    const usize to_arm = m_code_buf.size();
    emit(0);  // CBNZ X8, .arm
    halves();
    std::vector<ColdArmEntry> entries;
    entries.push_back({to_arm, [this, to_arm](i32 disp) {
        const usize to = to_arm + static_cast<usize>(disp / 4);
        return cbnz_x(8, cold_branch_disp(to_arm, to, 19, "unaligned store arm"));
    }});
    defer_cold_arm(std::move(entries), [=, this]() {
        const usize start = m_code_buf.size();
        // Halves for a multiple of 8 on one 4 KiB page, whose protection is
        // one; the fence and one store for the rest.
        emit(ubfx_x(8, at.base, 0, 3));
        const usize odd = m_code_buf.size();
        emit(0);
        if (at.disp >= 0) emit(add_x_imm(17, at.base, static_cast<u32>(at.disp)));
        else emit(sub_x_imm(17, at.base, static_cast<u32>(-at.disp)));
        emit(add_x_imm(8, 17, 15));
        emit(eor_x(8, 8, 17));
        const usize across = m_code_buf.size();
        emit(0);
        halves();
        const usize done = m_code_buf.size();
        emit(0);
        const usize whole = m_code_buf.size();
        m_code_buf[odd] = cbnz_x(8, static_cast<i64>(whole - odd) * 4);
        m_code_buf[across] = tbnz(8, 12, static_cast<i64>(whole - across) * 4);
        emit_vector_tso_fence();
        emit(q_access(true, vec, at.base, at.disp));
        m_code_buf[done] = b_imm(static_cast<i64>(m_code_buf.size() - done) * 4);
        if (u32 owner = 0; owning_insn(to_arm, owner)) {
            m_lean_variant_ranges.push_back({start, m_code_buf.size(), owner});
        }
    }, /*semantic_helper=*/false, /*calls_helper=*/false);
    return true;
}

bool JitCompiler::emit_direct_access256(u8 lo, u8 hi, u8 addr, bool store) {
    using namespace arm64;
    if (!direct_access_possible() || direct_refuses_constant(addr, 32)) return false;
    if (!store) {
        const DirectPlace at = direct_place(addr, 32, kNoStoreValue);
        m_const_ea.valid = false;
        emit(ldp_q_off(lo, hi, at.base, at.disp / 16));
        if (vector_access_fenced(false)) emit_vector_tso_fence();
        return true;
    }
    m_const_ea.valid = false;
    u8 ea = addr;
    if (!direct_access_base(ea) || ea == 8) emit(mov_x(ea = 9, addr));
    // Across two host pages the first register could be written before the
    // second is refused: such a store goes to GuestMemory as one.
    emit(add_x_imm(17, ea, 31));
    emit(eor_x(8, ea, 17));
    emit(ubfx_x(8, 8, kLinearHostPageShift, 1));
    const usize to_arm = m_code_buf.size();
    emit(0);  // CBNZ X8, .arm
    if (vector_access_fenced(true)) emit_vector_tso_fence();
    const u32 word = stp_q_off(lo, hi, ea, 0);
    emit(word);
    std::vector<ColdArmEntry> entries;
    entries.push_back({to_arm, [this, to_arm](i32 disp) {
        const usize to = to_arm + static_cast<usize>(disp / 4);
        return cbnz_x(8, cold_branch_disp(to_arm, to, 19, "page crossing store arm"));
    }});
    defer_cold_arm(std::move(entries), [=, this]() {
        const usize start = m_code_buf.size();
        emit_vector_tso_fence();
        // vitreo_jit_direct_slow: the words behind the call name the access,
        // and it returns behind them with every register kept.
        emit(ldr_x_uoff(30, REG_JIT_CTX, JIT_CTX_OFF_DIRECT_SLOW_ENTRY >> 3));
        emit(0xD63F03C0u);  // BLR X30
        emit(word);
        emit(kNop);
        emit(kNop);
        if (u32 owner = 0; owning_insn(to_arm, owner)) {
            m_lean_variant_ranges.push_back({start, m_code_buf.size(), owner});
        }
    }, /*semantic_helper=*/false, /*calls_helper=*/false);
    return true;
}

}  // namespace vitreo::cpu::jit
