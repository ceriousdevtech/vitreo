// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_memory_emit_direct32.cpp
/// @brief A 32-bit guest's accesses through its JIT view (direct_access.hpp).
///
///     ADD    Xn, X15, Wbase, UXTW       ; once per run of accesses
///     LDAPUR | STLUR  Rt, [Xn, #disp]
///
/// THE CHECK is the hardware's, as for x64 (jit_memory_emit_direct.cpp): a
/// refused access has done nothing, and its site gets a checked variant then.
///
/// THE ADDRESS. The view lies at a multiple of 4 GiB, so Xn's low half is a
/// guest address and [Xn, #disp] has the guest's 32-bit wrap: a displacement
/// that leaves the 4 GiB ends in the guard beside them, is refused, and the
/// variant takes the low half. That makes one Xn good for every access within
/// 256 bytes of it, whatever register the guest names them by. Two registers no
/// 32-bit lowering keeps a value in, X6 and X7, hold such addresses (Note), and
/// `push` or `pop` in between only moves the difference: an ADD or SUB of an
/// immediate to the base changes the note, not the register.
///
/// Notes are for straight lowerings (FieldAccessPlan::straight). Around a
/// branch or a loop of a lowering's own an access forms its address in X9.
///
/// ORDERING is that of the checked access: the RCpc acquire and the release.

#include "direct_access.hpp"
#include "jit_compiler.hpp"
#include "jit_compile_internal.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_memory_emit_internal.hpp"

namespace vitreo::cpu::jit {

namespace {

using Note = FieldAccessPlan::ViewNote;

/// A word that fills a store's value register from nothing else: a part of a
/// constant (MOVZ, MOVN, MOVK, ORR Rd, ZR, #imm) or a load from CpuState.
[[nodiscard]] constexpr bool is_value_word(u32 w) noexcept {
    return (w & 0x1F800000u) == 0x12800000u || (w & 0x7F8003E0u) == 0x320003E0u ||
           (w & 0xBFC003E0u) == (0xB9400000u | (u32{REG_CPU_STATE} << 5));
}
static_assert(is_value_word(arm64::movz_w(1, 7)));
static_assert(is_value_word(arm64::ldr_w_uoff(1, REG_CPU_STATE, 3)));
static_assert(!is_value_word(arm64::ldr_w_uoff(1, REG_JIT_CTX, 3)));
[[nodiscard]] constexpr bool unscaled(u32 by) noexcept {
    return static_cast<i32>(by) >= -256 && static_cast<i32>(by) <= 255;
}
[[nodiscard]] constexpr u8 rd(u32 w) noexcept { return static_cast<u8>(w & 31u); }
[[nodiscard]] constexpr u8 rn(u32 w) noexcept { return static_cast<u8>((w >> 5) & 31u); }

/// ADD or SUB (immediate), either width: what it adds, mod 2^32.
[[nodiscard]] constexpr bool adds_immediate(u32 w, u32& by) noexcept {
    const u32 kind = w & 0x7F800000u;
    if (kind != 0x11000000u && kind != 0x51000000u) return false;
    const u32 imm = ((w >> 10) & 0xFFFu) << (((w >> 22) & 1u) * 12u);
    by = kind == 0x11000000u ? imm : 0u - imm;
    return true;
}
static_assert([] {
    u32 by = 0;
    return adds_immediate(arm64::sub_w_imm(12, 12, 4), by) && by == 0u - 4u &&
           adds_immediate(arm64::add_x_imm(12, 12, 8), by) && by == 8u &&
           !adds_immediate(arm64::subs_w_imm(12, 12, 4), by);
}());

/// The words before @p end that put a constant into W@p reg, as emit_mov_imm32
/// does: one MOVZ or MOVN, or MOVZ and MOVK. Their number, or 0.
[[nodiscard]] u32 constant_before(const std::vector<u32>& code, usize first, usize end, u8 reg,
                                  u32& value) noexcept {
    if (end <= first || rd(code[end - 1]) != reg) return 0;
    const u32 w = code[end - 1];
    const u32 imm = (w >> 5) & 0xFFFFu;
    const u32 shift = ((w >> 21) & 1u) * 16u;
    if ((w & 0xFF800000u) == 0x52800000u) {
        value = imm << shift;
        return 1;
    }
    if ((w & 0xFF800000u) == 0x12800000u) {
        value = ~(imm << shift);
        return 1;
    }
    if ((w & 0xFFE00000u) == 0x72A00000u && end >= first + 2 &&
        (code[end - 2] & 0xFFE0001Fu) == (0x52800000u | reg)) {
        value = (imm << 16) | ((code[end - 2] >> 5) & 0xFFFFu);
        return 2;
    }
    return 0;
}

/// Whether X@p reg is the home of a guest register, which later accesses are
/// likely to be based on again.
[[nodiscard]] constexpr bool guest_home(u8 reg) noexcept {
    return reg == REG_PIN_ESP || reg == REG_PIN_EBP || (reg >= 23 && reg <= 28);
}

/// A branch, or the place of one that is still to be written. What it leads to
/// may come back with other values in the scratch registers.
[[nodiscard]] constexpr bool branches(u32 w) noexcept {
    return w == 0 || (w & 0x7C000000u) == 0x14000000u ||  // B, BL
           (w & 0xFF000000u) == 0x54000000u ||            // B.cond
           (w & 0x7C000000u) == 0x34000000u ||            // CBZ, CBNZ, TBZ, TBNZ
           (w & 0xFE000000u) == 0xD6000000u;              // BR, BLR, RET
}

/// @p note as of @p end, if its register still holds what it says: every word
/// since then is asked.
void bring_forward(Note& note, const std::vector<u32>& code, usize end) noexcept {
    if (!note.valid) return;
    for (usize i = note.pos; i < end; ++i) {
        const u32 w = code[i];
        if (const DirectAccess a = decode_direct32_access(w); a && a.writes()) continue;
        // What replaces a refused access of another form may use the register.
        const u8 through = rn(w);
        if (branches(w) || word_may_write(w, note.reg) ||
            ((w & 0x0A000000u) == 0x08000000u && through != REG_CPU_STATE &&
             through != REG_JIT_CTX && through != 31 && !decode_direct32_access(w))) {
            note.valid = false;
            return;
        }
        if (note.constant || !word_may_write(w, note.base)) continue;
        u32 by = 0;
        if (!adds_immediate(w, by) || rd(w) != note.base || rn(w) != note.base) {
            note.valid = false;
            return;
        }
        note.offset -= by;
    }
    if (note.pos < end) note.pos = end;
}

}  // namespace

void JitCompiler::view_past_exit(usize branch_pos) noexcept {
    for (Note& note : m_field.view) {
        bring_forward(note, m_code_buf, branch_pos);
        if (note.valid && note.pos == branch_pos) note.pos = branch_pos + 1;
    }
}

bool JitCompiler::direct32_possible() const noexcept {
    return !m_block_is_64bit && m_cfg.linear32_jit_view && !m_direct_given_up &&
           m_linear_base_pinned && m_pins_live && !m_store_ring_stores && !image_emit_thread();
}

/// What the words before this access say of the address in W@p addr.
JitCompiler::ViewAddress JitCompiler::view_address_of(u8 addr, u8 store_value) const {
    const usize first = m_insn_pos_count != 0 ? m_insn_arm_pos[m_insn_pos_count - 1] : 0;
    ViewAddress plain{addr, false, 0, m_code_buf.size(), 0};
    // The words that fill a guest register are not the address's alone.
    if (!m_field.straight || guest_home(addr) || m_insn_pos_count == 0 ||
        m_insn_pos_count >= kMaxInsnArmPos) {
        return plain;
    }
    // What a store stores may have been put into its register since.
    usize end = m_code_buf.size();
    while (store_value != kNoStoreValue && store_value != addr && end > first &&
           m_code_buf.size() - end < 2 && is_value_word(m_code_buf[end - 1]) &&
           rd(m_code_buf[end - 1]) == store_value) {
        --end;
    }
    ViewAddress at{addr, false, 0, end, 0};
    while (at.words < 5 && at.formed > first) {
        const u32 w = m_code_buf[at.formed - 1];
        if (rd(w) != addr) break;
        u32 by = 0;
        u32 words = 1;
        u8 from = addr;
        const u8 rm = static_cast<u8>((w >> 16) & 31u);
        if (adds_immediate(w, by)) {
            from = rn(w);
        } else if (w == arm64::mov_w(addr, rm) || w == arm64::mov_x(addr, rm)) {
            from = rm;
        } else if ((rm == REG_SCRATCH3 || rm == 5) && w == arm64::add_w(addr, rn(w), rm)) {
            // A displacement too far for an immediate, in the temporary it is
            // formed in.
            const u32 constant = constant_before(m_code_buf, first, at.formed - 1, rm, by);
            if (constant == 0) break;
            words += constant;
            from = rn(w);
        } else {
            words = constant_before(m_code_buf, first, at.formed, addr, by);
            if (words == 0) break;
            at.constant = true;
            at.offset += by;
            at.formed -= words;
            at.words += words;
            return at;
        }
        if (from == 31) break;
        at.offset += by;
        at.formed -= words;
        at.words += words;
        if (from != addr) {
            at.base = from;
            break;
        }
    }
    // The base has to be there still: a sum onto itself only when all of it
    // goes, and not where the store's value has replaced it.
    if ((at.base == addr && at.words != 0 && !m_field.only_use) ||
        (end != m_code_buf.size() && at.base == store_value)) {
        return plain;
    }
    return at;
}

bool JitCompiler::emit_view_access(u8 value, const ViewAddress& at, u8 addr, int width,
                                   bool store) {
    FieldAccessPlan& f = m_field;
    // One known to cross 16 bytes is never done by the direct form.
    if (at.constant && ((at.offset ^ (at.offset + static_cast<u32>(width) - 1u)) >> 4) != 0) {
        return false;
    }
    const auto access = [&](u8 reg, u32 by) {
        emit(arm64::ordered_unscaled(store, value, reg, static_cast<i32>(by), width));
        return true;
    };
    const auto drop_words = [&] {
        if (!f.only_use || at.words == 0) return;
        const auto from = m_code_buf.begin() + static_cast<std::ptrdiff_t>(at.formed);
        m_code_buf.erase(from, from + static_cast<std::ptrdiff_t>(at.words));
    };
    if (!f.straight) {
        const u8 reg = value == 9 ? u8{8} : u8{9};
        emit(arm64::add_x_uxtw(reg, REG_VIEW_BASE, at.base));
        return access(reg, at.offset);
    }

    // The words of the address change nothing but its register, and those of a
    // store's value nothing but that one's.
    Note* mine = nullptr;
    Note* near = nullptr;
    for (Note& note : f.view) {
        bring_forward(note, m_code_buf, at.formed);
        if (!note.valid) continue;
        if (addr == note.reg || (store && value == note.reg)) {
            note.valid = false;
            continue;
        }
        if (note.constant != at.constant || (!at.constant && note.base != at.base)) continue;
        mine = &note;
        if (unscaled(at.offset - note.offset)) near = &note;
    }
    if (near != nullptr) {
        drop_words();
        near->pos = m_code_buf.size();
        near->used = ++f.view_clock;
        return access(near->reg, at.offset - near->offset);
    }

    // Is the base worth a note? A scratch register is gone soon.
    const bool keep = at.constant || guest_home(at.base);
    Note* slot = nullptr;
    if (keep) {
        for (Note& note : f.view) {
            if (store && value == f.view_register(note)) continue;
            if (&note == mine || !note.valid) {
                slot = &note;
                if (&note == mine) break;
            } else if (slot == nullptr || (slot->valid && note.used < slot->used)) {
                slot = &note;
            }
        }
    }
    const u8 reg = slot != nullptr ? f.view_register(*slot) : value == 9 ? u8{8} : u8{9};
    // From the base itself when the access reaches it, else from the sum, which
    // then serves the accesses near this one.
    const bool from_base = !at.constant && unscaled(at.offset) &&
                           (at.base != addr || at.words == 0 || f.only_use);
    if (from_base) {
        drop_words();
        emit(arm64::add_x_uxtw(reg, REG_VIEW_BASE, at.base));
    } else {
        emit(arm64::add_x_uxtw(reg, REG_VIEW_BASE, addr));
    }
    const u32 origin = from_base ? 0u : at.offset;
    if (slot != nullptr) {
        const bool constant = at.constant;
        *slot = Note{true, constant, reg, constant ? u8{0xFF} : at.base, origin,
                     m_code_buf.size(), ++f.view_clock};
    }
    return access(reg, at.offset - origin);
}

bool JitCompiler::emit_direct32(u8 value, u8 addr, int width, bool store) {
    if (!direct32_possible()) return false;
    return emit_view_access(value, view_address_of(addr, store ? value : kNoStoreValue), addr,
                            width, store);
}

bool JitCompiler::emit_direct32_at(u8 value, u8 base, i32 disp, int width, bool store) {
    if (!direct32_possible() || !unscaled(static_cast<u32>(disp))) return false;
    return emit_view_access(value,
                            ViewAddress{base, false, static_cast<u32>(disp), m_code_buf.size(), 0},
                            base, width, store);
}

/// PUSH: the store, then ESP. A refused store leaves ESP as it was, and
/// `push esp` stores what ESP held before.
bool JitCompiler::emit_direct32_push(u8 value) {
    if (!direct32_possible()) return false;
    publish_pending_stub_store();
    if (!emit_direct32_at(value, REG_PIN_ESP, -4, 4, /*store=*/true)) return false;
    emit(arm64::sub_w_imm(REG_PIN_ESP, REG_PIN_ESP, 4));
    m_esp_frame_live = false;
    return true;
}

/// The value at ESP to W@p into, then ESP up by @p release. A refused load
/// leaves both as they were.
bool JitCompiler::emit_direct32_pop(u8 into, u32 release) {
    if (!direct32_possible() || release > 0xFFFu) return false;
    if (!emit_direct32_at(into, REG_PIN_ESP, 0, 4, /*store=*/false)) return false;
    if (into != REG_PIN_ESP) emit(arm64::add_w_imm(REG_PIN_ESP, REG_PIN_ESP, release));
    m_esp_frame_live = false;
    return true;
}

/// Lowerings in which every access forms its address right before it, in a
/// register nothing reads after the access, and which run in a straight line:
/// a branch in them, if any, goes forward and passes no access.
bool JitCompiler::view_straight(const DecodedInstruction& insn) noexcept {
    if (insn.prefixes.vex || insn.prefixes.evex || insn.prefixes.lock ||
        insn.prefixes.address_size) {
        return false;
    }
    switch (insn.opcode) {
    case Opcode::MOV_R32_RM32: case Opcode::MOV_RM32_R32: case Opcode::MOV_RM32_IMM32:
    case Opcode::MOV_R8_RM8: case Opcode::MOV_RM8_R8: case Opcode::MOV_RM8_IMM8:
    case Opcode::MOV_R16_RM16: case Opcode::MOV_RM16_R16: case Opcode::MOV_RM16_IMM16:
    case Opcode::MOV_AL_MOFFS8: case Opcode::MOV_MOFFS8_AL:
    case Opcode::MOV_EAX_MOFFS32: case Opcode::MOV_MOFFS32_EAX:
    case Opcode::MOVZX_R16_RM8: case Opcode::MOVZX_R32_RM8: case Opcode::MOVZX_R32_RM16:
    case Opcode::MOVSX_R16_RM8: case Opcode::MOVSX_R32_RM8: case Opcode::MOVSX_R32_RM16:
    case Opcode::ADD_RM32_R32: case Opcode::ADD_R32_RM32:
    case Opcode::ADD_RM32_IMM32: case Opcode::ADD_RM32_IMM8:
    case Opcode::SUB_RM32_R32: case Opcode::SUB_R32_RM32:
    case Opcode::SUB_RM32_IMM32: case Opcode::SUB_RM32_IMM8:
    case Opcode::AND_RM32_R32: case Opcode::AND_R32_RM32:
    case Opcode::AND_RM32_IMM32: case Opcode::AND_RM32_IMM8:
    case Opcode::OR_RM32_R32: case Opcode::OR_R32_RM32:
    case Opcode::OR_RM32_IMM32: case Opcode::OR_RM32_IMM8:
    case Opcode::XOR_RM32_R32: case Opcode::XOR_R32_RM32:
    case Opcode::XOR_RM32_IMM32: case Opcode::XOR_RM32_IMM8:
    case Opcode::CMP_RM32_R32: case Opcode::CMP_R32_RM32:
    case Opcode::CMP_RM32_IMM32: case Opcode::CMP_RM32_IMM8:
    case Opcode::TEST_RM32_R32: case Opcode::TEST_RM32_IMM32:
    case Opcode::NOT_RM32: case Opcode::NEG_RM32:
    case Opcode::TEST_RM8_IMM8: case Opcode::TEST_RM8_R8:
    case Opcode::CMP_RM8_IMM8: case Opcode::CMP_RM8_R8: case Opcode::CMP_R8_RM8:
    case Opcode::ADD_R8_RM8: case Opcode::ADD_RM8_R8: case Opcode::ADD_RM8_IMM8:
    case Opcode::OR_R8_RM8: case Opcode::OR_RM8_R8: case Opcode::OR_RM8_IMM8:
    case Opcode::AND_R8_RM8: case Opcode::AND_RM8_R8: case Opcode::AND_RM8_IMM8:
    case Opcode::SUB_R8_RM8: case Opcode::SUB_RM8_R8: case Opcode::SUB_RM8_IMM8:
    case Opcode::XOR_R8_RM8: case Opcode::XOR_RM8_R8: case Opcode::XOR_RM8_IMM8:
    case Opcode::PUSH_R32: case Opcode::PUSH_IMM32: case Opcode::PUSH_IMM8:
    case Opcode::PUSH_RM32: case Opcode::POP_R32: case Opcode::LEAVE:
    case Opcode::CALL_REL32: case Opcode::CALL_RM32: case Opcode::JMP_RM32:
    case Opcode::RET_NEAR: case Opcode::RET_NEAR_IMM16:
    case Opcode::MOVSS_XMM_XMMM32: case Opcode::MOVSS_XMMM32_XMM:
    case Opcode::MOVD_XMM_RM32: case Opcode::MOVD_RM32_XMM:
    case Opcode::MOVQ_XMM_XMMM64: case Opcode::MOVQ_XMMM64_XMM:
        return true;
    default:
        return false;
    }
}

}  // namespace vitreo::cpu::jit
