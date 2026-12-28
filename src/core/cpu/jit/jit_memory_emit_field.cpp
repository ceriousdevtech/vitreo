// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
/// @file jit_memory_emit_field.cpp
/// @brief `[base + disp]` accesses: the displacement in the access itself, and
/// one page index and one host address for a run of them.
///
/// The ordinary checked access (jit_memory_emit_linear64_guard.cpp) takes a
/// finished address, so a field of an object costs an ADD for the guest
/// address, a shift, the check-byte load, its branch, an ADD for the host
/// address and the access. Here all of them work on the object's base:
///
///     LSR   X3, Xbase, #14            ; once per run of accesses
///     ADD   X17, X14, Xbase           ; once per run of accesses
///     LDRH  W8, [X15, X3]             ; the base's host page and the next one
///     (AND  W8, W8, #MixedRead bits)  ; a load
///     CBNZ  X8, .cold
///     LDAPUR | STLUR Rt, [X17, #disp]
///
/// (LDRB and, for a load, TBNZ #MixedRead when the displacement is zero.)
///
/// THE CHECK. Every access reads its own check bytes, right before it touches
/// the page, exactly like the ordinary one: nothing about a page's protection,
/// its code or its write watch is carried from one access to the next, only
/// arithmetic on a register that has not changed. The displacement is below one
/// host page, so the access starts in the base's page or in the next. Two bytes
/// that are both zero say that either is plain, whichever it is. Anything else,
/// a base in the last page of the address space or past it, and an access that
/// crosses a 16-byte granule (the only kind that can cross a page) go to the
/// cold side:
///  * a check byte that is not zero takes the branch;
///  * the check map ends at the VA limit, so the LDRH faults for a base the
///    reservation does not cover, and for one whose next page it does not;
///  * LDAPUR / STLUR raise an alignment fault on a granule crossing, before
///    they access anything.
/// The fault handler rewrites LDRH to a branch to .cold (linear_fault.cpp).
///
/// A load may read a page of which part is read-only, that holds code or that
/// is watched for writes. Such pages are common: a PE's 4 KiB sections put
/// .rdata beside .data in one host page, vtables beside the objects that use
/// them. So a load masks the two bits that do stop a read. (Taking the branch
/// for them and coming back from the cold side saves the word and costs more
/// than the whole form gains: 7% on the vtable walk of tools/stress, ueshape1.)
/// A garbage collector keeps every object in write-watched memory: while such
/// an allocation is alive stores keep the ordinary form.
///
/// THE COLD SIDE is the ordinary checked access on the finished address, with
/// its own stub, page test and faults, and is an interval of its instruction in
/// the precise-RIP map. It then puts back what a later access relies on.
///
/// ORDERING is that of the ordinary access: LDAPUR and STLUR are the RCpc
/// acquire and the release (Arm ARM B2.3) with an immediate.

#include "jit_compiler.hpp"
#include "jit_compile_internal.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "jit_memory_emit_internal.hpp"
#include "core_jit_switches.hpp"
#include "ir/jit_ir.hpp"

#include <algorithm>
#include <array>
#include <cassert>

namespace vitreo::cpu::jit {

namespace {

constexpr u8 kIndex = FieldAccessPlan::kIndex;
constexpr u8 kHost = FieldAccessPlan::kHost;
constexpr u8 kCheck = FieldAccessPlan::kCheck;

static_assert(kFieldReadMask == 0x01010101u << kLinearCheckMixedReadBit);

[[nodiscard]] constexpr bool is_scratch(u8 r) noexcept {
    return r == kIndex || r == kHost || r == kCheck;
}
/// MOVZ, MOVN or MOVK, or ORR Rd, ZR, #imm: a word of a constant.
[[nodiscard]] constexpr bool is_constant_word(u32 w) noexcept {
    return (w & 0x1F800000u) == 0x12800000u || (w & 0x7F8003E0u) == 0x320003E0u;
}
[[nodiscard]] constexpr bool unscaled(i32 d) noexcept { return d >= -256 && d <= 255; }

/// Lowerings in which every memory access forms its address right before it,
/// in a register nothing else reads, and which run in a straight line: a
/// branch in them, if any, goes forward and passes no access.
[[nodiscard]] bool straight_accesses(const DecodedInstruction& insn) noexcept {
    if (insn.prefixes.vex || insn.prefixes.evex || insn.prefixes.lock ||
        insn.prefixes.address_size) {
        return false;
    }
    switch (insn.opcode) {
    case Opcode::MOV_R64_RM64: case Opcode::MOV_RM64_R64:
    case Opcode::MOV_R32_RM32: case Opcode::MOV_RM32_R32:
    case Opcode::MOV_RM64_IMM32: case Opcode::MOV_RM32_IMM32:
    case Opcode::MOV_R8_RM8: case Opcode::MOV_RM8_R8: case Opcode::MOV_RM8_IMM8:
    case Opcode::MOVSXD_R64_RM32:
    case Opcode::MOVSX_R64_RM8: case Opcode::MOVZX_R64_RM8:
    case Opcode::MOVSX_R64_RM16: case Opcode::MOVZX_R64_RM16:
    case Opcode::MOVZX_R32_RM8: case Opcode::MOVZX_R32_RM16:
    case Opcode::MOVSX_R32_RM8: case Opcode::MOVSX_R32_RM16:
    // Read, or read, compute and write back.
    case Opcode::ADD_R64_RM64: case Opcode::ADD_RM64_R64:
    case Opcode::ADD_RM64_IMM8: case Opcode::ADD_RM64_IMM32:
    case Opcode::SUB_R64_RM64: case Opcode::SUB_RM64_R64:
    case Opcode::SUB_RM64_IMM8: case Opcode::SUB_RM64_IMM32:
    case Opcode::AND_R64_RM64: case Opcode::AND_RM64_R64:
    case Opcode::OR_R64_RM64: case Opcode::OR_RM64_R64:
    case Opcode::XOR_R64_RM64: case Opcode::XOR_RM64_R64:
    case Opcode::CMP_R64_RM64: case Opcode::CMP_RM64_R64:
    case Opcode::CMP_RM64_IMM8: case Opcode::CMP_RM64_IMM32:
    case Opcode::TEST_RM64_R64: case Opcode::TEST_RM64_IMM32:
    case Opcode::CMP_R32_RM32: case Opcode::CMP_RM32_R32:
    case Opcode::CMP_RM32_IMM8: case Opcode::CMP_RM32_IMM32:
    case Opcode::TEST_RM32_R32: case Opcode::TEST_RM32_IMM32:
    case Opcode::ADD_R32_RM32: case Opcode::SUB_R32_RM32: case Opcode::AND_R32_RM32:
    case Opcode::OR_R32_RM32: case Opcode::XOR_R32_RM32:
    case Opcode::INC_RM64: case Opcode::DEC_RM64:
    case Opcode::INC_RM32: case Opcode::DEC_RM32:
    case Opcode::MOVSD_XMM_XMMM64: case Opcode::MOVSD_XMMM64_XMM:
    case Opcode::MOVQ_XMM_RM64: case Opcode::MOVQ_RM64_XMM: case Opcode::MOVD_RM32_XMM:
    case Opcode::MOVLPS_XMM_M64: case Opcode::MOVLPD_XMM_M64:
    case Opcode::MOVHPS_XMM_M64: case Opcode::MOVHPD_XMM_M64:
        return true;
    default:
        return false;
    }
}

/// How many instructions ahead a run of accesses is looked for.
constexpr u32 kLookAhead = 12;

}  // namespace

bool JitCompiler::field_access_possible() const noexcept {
    return m_block_is_64bit && m_cfg.linear64 && m_cfg.linear64_hw_protect &&
           !m_cfg.linear64_jit_view && m_cfg.linear64_range_by_fault &&
           m_linear_base_pinned && m_pins_live && m_cfg.tso_mode != TsoMode::Off &&
           m_cfg.tso_crossing_fault && m_cfg.tso_use_ldapr && !scalar_stack_plain() &&
           !m_store_ring_stores && !image_emit_thread() && cold_arm_deferrable() &&
           m_insn_pos_count != 0 && m_insn_pos_count < kMaxInsnArmPos && have_lrcpc2() &&
           !switches::core_jit::jit_probe_scalar_plain.enabled();
}

void JitCompiler::field_begin_instruction(const DecodedInstruction* insns, u32 index, u32 count) {
    FieldAccessPlan& f = m_field;
    const DecodedInstruction& insn = insns[index];
    f.more = false;
    if (!m_block_is_64bit) {
        f.straight = f.only_use = direct32_possible() && view_straight(insn);
        return;
    }
    f.straight = f.only_use = straight_accesses(insn);
    if (!f.straight) return;
    const auto field = [](const DecodedInstruction& at) -> const MemoryOperand* {
        for (u8 n = 0; n < at.operand_count; ++n) {
            const Operand& o = at.operands[n];
            if (!is_mem(o)) continue;
            const MemoryOperand& m = o.mem;
            return m.segment == SegReg::Default && m.has_base() && !m.has_index() &&
                           !m.has_absolute && !m.is_rip_relative() && m.disp >= 0 && m.disp < 4096
                       ? &m : nullptr;
        }
        return nullptr;
    };
    const MemoryOperand* const mine = field(insn);
    if (mine == nullptr) return;
    // Only a hint: it decides between two forms of one length.
    const auto writes_base = [&](const DecodedInstruction& at) {
        return at.operand_count != 0 && is_register_operand(at.operands[0].type) &&
               at.operands[0].reg == mine->base;
    };
    for (u32 i = index; i + 1 < count && i < index + kLookAhead && !writes_base(insns[i]);) {
        ++i;
        const MemoryOperand* const other = field(insns[i]);
        if (other != nullptr && other->base == mine->base && straight_accesses(insns[i])) {
            f.more = true;
            return;
        }
    }
}

void JitCompiler::plan_field_values(const ir::IrBlock& block) {
    m_field_values.clear();
    m_field_left.clear();
    if (!m_block_is_64bit) return;
    m_field_values.resize(block.next_value);
    m_field_left.assign(block.next_value, 0);
    for (u32 v = 0; v < block.next_value; ++v) m_field_values[v].root = v;
    // The value each guest register was last read as or written with.
    std::array<u32, 16> reg;
    reg.fill(ir::kInvalidValue);
    const auto constant = [&](const ir::Operand& o, i64& out) {
        if (o.kind != ir::OperandKind::Value || o.as_value() >= block.next_value ||
            !m_field_values[o.as_value()].is_const) {
            return false;
        }
        out = m_field_values[o.as_value()].disp;
        return true;
    };
    for (const ir::Inst& in : block.insts) {
        for (u32 n = 0; n < in.operand_count; ++n) {
            if (in.operands[n].kind == ir::OperandKind::Value &&
                in.operands[n].as_value() < block.next_value) {
                ++m_field_values[in.operands[n].as_value()].uses;
            }
        }
        FieldValue* const out = in.defines_value() && in.result < block.next_value
                                    ? &m_field_values[in.result] : nullptr;
        // base + imm, on top of what the base itself is.
        const auto offset = [&](const ir::Operand& base, i64 imm) {
            if (out == nullptr || base.kind != ir::OperandKind::Value ||
                base.as_value() >= block.next_value || imm < 0 || imm >= 4096) {
                return;
            }
            out->root = base.as_value();
            out->disp = imm;
        };
        switch (in.op) {
        case ir::Op::Const:
            if (out != nullptr) {
                out->is_const = true;
                out->disp = static_cast<i64>(in.operands[0].payload);
            }
            break;
        case ir::Op::GprRead: {
            const ir::GuestReg r = in.operands[0].as_gpr();
            if (out == nullptr || r.width != ir::Type::I64 || r.index >= 16) break;
            if (reg[r.index] == ir::kInvalidValue) reg[r.index] = in.result;
            else out->same_as = reg[r.index];
            break;
        }
        case ir::Op::GprWrite: {
            const ir::GuestReg r = in.operands[0].as_gpr();
            const u8 whole = ir::architectural_gpr(r.width, r.index);
            if (whole >= 16) break;
            reg[whole] = r.width == ir::Type::I64 && in.operands[1].kind == ir::OperandKind::Value
                             ? in.operands[1].as_value() : ir::kInvalidValue;
            break;
        }
        case ir::Op::Join:
            reg.fill(ir::kInvalidValue);  // a branch may have skipped a write
            break;
        case ir::Op::Lea:
            if (in.type == ir::Type::I64 && in.operands[1].kind == ir::OperandKind::None)
                offset(in.operands[0], static_cast<i64>(in.operands[3].payload));
            break;
        case ir::Op::Add: {
            i64 imm = 0;
            if (in.type == ir::Type::I64 && constant(in.operands[1], imm))
                offset(in.operands[0], imm);
            break;
        }
        case ir::Op::Load:
        case ir::Op::Store:
            if (in.mem.width != ir::Type::V128 && in.operands[0].kind == ir::OperandKind::Value)
                ++m_field_left[field_root(in.operands[0].as_value())];
            break;
        default:
            break;
        }
    }
}

u32 JitCompiler::field_root(u32 value) const noexcept {
    if (value >= m_field_values.size()) return 0;
    const u32 base = m_field_values[value].root;
    const u32 same = m_field_values[base].same_as;
    return same != ir::kInvalidValue ? same : base;
}

void JitCompiler::note_field_address(u32 value) {
    FieldAccessPlan& f = m_field;
    f.straight = f.only_use = f.more = false;
    if (value >= m_field_values.size()) return;
    f.straight = true;
    f.only_use = m_field_values[value].uses == 1;
    u32& left = m_field_left[field_root(value)];
    if (left != 0) --left;
    f.more = left != 0;
}

bool JitCompiler::emit_field_access(u8 value, u8 addr, int width, bool store) {
    using namespace arm64;
    FieldAccessPlan& f = m_field;
    if (!f.straight || !field_access_possible()) return false;
    // A constant address is decided at compile time.
    if (m_const_ea.valid && m_const_ea.reg == addr && m_const_ea.pos == m_code_buf.size()) {
        return false;
    }
    if (value == 31 && !store) return false;

    // What the address is made of: `ADD Xaddr, Xbase, #disp` or `MOV Xaddr,
    // Xbase` as the last word before a store's constant, or as one that an
    // earlier access took note of.
    u8 base = addr;
    i32 disp = 0;
    u32 dropped = 0;
    const usize first = m_insn_arm_pos[m_insn_pos_count - 1];
    usize formed = m_code_buf.size();
    while (store && formed > first && m_code_buf.size() - formed < 4 &&
           is_constant_word(m_code_buf[formed - 1]) &&
           (m_code_buf[formed - 1] & 31u) == value && value != addr) {
        --formed;
    }
    const usize constant_words = m_code_buf.size() - formed;
    if (formed > first) {
        --formed;
        const u32 word = m_code_buf[formed];
        const u8 from = static_cast<u8>((word >> 5) & 31u);
        const u8 moved = static_cast<u8>((word >> 16) & 31u);
        if ((word & 0xFFC0001Fu) == (0x91000000u | addr) && from != 31) {
            base = from;
            disp = static_cast<i32>((word >> 10) & 0xFFFu);
        } else if (word == mov_x(addr, moved) && moved != 31) {
            base = moved;
        }
        if (base == value && constant_words != 0) {
            base = addr;  // the constant went into the base's register
            disp = 0;
        }
        if (base != addr || disp != 0) {
            if (f.only_use) {
                dropped = word;
                m_code_buf.erase(m_code_buf.begin() + static_cast<std::ptrdiff_t>(formed));
            } else if (base == addr) {
                disp = 0;  // ADD Xn, Xn, #imm: the base is gone
            }
        }
    }
    FieldAccessPlan::Shared& run = f.shared;
    const auto live = [&](u8 reg) { return !register_written_since(run.pos, reg); };
    if (dropped == 0 && base == addr && f.note.valid && f.note.address == addr &&
        run.valid && run.base == f.note.base && !register_written_since(f.note.pos, addr) &&
        live(run.base)) {
        base = f.note.base;
        disp = f.note.disp;
    }
    const auto decline = [&] {
        if (dropped != 0) {
            m_code_buf.insert(m_code_buf.begin() + static_cast<std::ptrdiff_t>(formed), dropped);
        }
        return false;
    };
    if (is_scratch(base) || base == 31 || (!store && is_scratch(value))) return decline();
    const bool same_base = run.valid && run.base == base && live(base);
    bool have_index = same_base && live(kIndex);
    bool have_host = same_base && live(kHost);

    // The value of a store that sits in a scratch register goes to the one the
    // cold side wants it in anyway.
    const bool move_value = store && is_scratch(value);
    if (move_value) {
        if (base == kStoreValueAbi || addr == kStoreValueAbi) return decline();
        // (MOV X5 touches none of the registers above.)
    }
    // The register the cold side puts the finished address in.
    const u8 address = is_scratch(addr) ? u8{9} : addr;
    if (disp != 0 && store && value == address) return decline();
    // An address word that stays, and that the check does not overwrite.
    const bool have_address = dropped == 0 && !is_scratch(addr);

    if (store && m_memory.linear_watch_live()) return decline();
    const bool mask = !store && disp != 0;

    const i32 delta = have_host ? disp - run.host_disp : 0;
    const bool in_reach = have_host && unscaled(delta);
    const u32 host_words = in_reach ? 0u
                           : unscaled(disp) || have_address || have_host ? 1u : 2u;
    const u32 words = (move_value && constant_words == 0 ? 1u : 0u) + (have_index ? 0u : 1u) + 2u +
                      (mask ? 1u : 0u) + host_words + 1u;
    u32 ordinary = 5u + (dropped != 0 ? 1u : 0u);
    if (!store) {
        ordinary += is_scratch(addr) ? 1u : 0u;
    } else if (is_scratch(addr) || is_scratch(value) || value == 4) {
        ordinary += (addr != 9 ? 1u : 0u) + (value != kStoreValueAbi ? 1u : 0u);
    }
    if (words > ordinary || (words == ordinary && !f.more)) return decline();

    if (move_value) {
        // A constant is made there instead: the check overwrites `value`.
        for (usize i = m_code_buf.size() - constant_words; i < m_code_buf.size(); ++i) {
            m_code_buf[i] = (m_code_buf[i] & ~31u) | kStoreValueAbi;
        }
        if (constant_words == 0) emit(mov_x(kStoreValueAbi, value));
        value = kStoreValueAbi;
    }
    const usize arm_index = f.arms.size();
    const auto relied_on = [&](usize from, bool FieldAccessPlan::Arm::* what) {
        for (usize i = from; i < arm_index; ++i) f.arms[i].*what = true;
    };
    if (have_index) {
        relied_on(run.index_arm, &FieldAccessPlan::Arm::restore_index);
    } else {
        emit(lsr_x_imm(kIndex, base, static_cast<u8>(kLinearHostPageShift)));
        run.index_arm = arm_index;
    }
    i32 at = disp;
    if (have_host) relied_on(run.host_arm, &FieldAccessPlan::Arm::restore_host);
    else run.host_arm = arm_index;
    if (in_reach) {
        at = delta;
    } else if (unscaled(disp)) {
        emit(add_x(kHost, REG_LINEAR_BASE, base));
        run.host_disp = 0;
        run.host_arm = arm_index;
    } else {
        if (have_host) {
            emit(delta > 0 ? add_x_imm(kHost, kHost, static_cast<u32>(delta))
                           : sub_x_imm(kHost, kHost, static_cast<u32>(-delta)));
        } else if (have_address) {
            emit(add_x(kHost, REG_LINEAR_BASE, addr));
        } else {
            emit(add_x(kHost, REG_LINEAR_BASE, base));
            emit(add_x_imm(kHost, kHost, static_cast<u32>(disp)));
        }
        run.host_disp = disp;
        at = 0;
    }
    // A load of the base's own page asks only what stops a read.
    const bool bit_test = !store && disp == 0;
    emit(disp == 0 ? ldrb_reg(kCheck, REG_LINEAR64_CHECK_MAP, kIndex)
                   : ldrh_reg(kCheck, REG_LINEAR64_CHECK_MAP, kIndex));
    if (mask) emit(and_w_imm(kCheck, kCheck, kFieldReadMask));
    const usize branch = m_code_buf.size();
    emit(0);  // CBNZ X8 | TBNZ W8, #MixedRead, .cold
    emit(ordered_unscaled(store, value, kHost, at, width));

    FieldAccessPlan::Arm arm;
    arm.branch_pos = branch;
    arm.return_pos = m_code_buf.size();
    arm.owner = m_insn_pos_count - 1;
    arm.disp = disp;
    arm.host_disp = run.host_disp;
    arm.xmm_live = m_xmm_cache;
    arm.value = value;
    arm.base = base;
    arm.address = address;
    arm.width = static_cast<u8>(width);
    arm.store = store;
    arm.bit_test = bit_test;
    arm.spill_nzcv = m_flags.stub_spill_nzcv;
    arm.restore_nzcv = m_flags.nzcv_hold_depth != 0;
    arm.nzcv_kind = nzcv_kind_byte(m_flags.nzcv != NzcvState::None ? m_flags.nzcv
                                                                   : m_flags.incoming_nzcv);
    f.arms.push_back(arm);

    // Nothing holds past a load into the base, or a cold side that puts the
    // finished address there.
    run.valid = (store || value != base) && (disp == 0 || address != base);
    run.base = base;
    run.pos = m_code_buf.size();
    f.note = {dropped == 0 && base != addr && (store || value != addr), addr, base, disp,
              m_code_buf.size()};
    m_const_ea.valid = false;
    m_esp_frame_live = false;
    return true;
}

bool JitCompiler::field_access_at(usize pos) const noexcept {
    return std::any_of(m_field.arms.begin(), m_field.arms.end(),
                       [&](const FieldAccessPlan::Arm& a) { return a.return_pos == pos + 1; });
}

void JitCompiler::emit_flush_field_arms() {
    using namespace arm64;
    if (m_field.arms.empty()) return;
    AttrScope attr_scope(*this, EmitAttribution::ColdArms);
    const u16 saved_xmm = m_xmm_cache;
    const bool saved_stack = m_last_ea_stack;
    const bool saved_esp = m_esp_frame_live;
    const bool saved_spill = m_flags.stub_spill_nzcv;
    const usize saved_rip_pos = m_rip_reg_pos;
    m_const_ea.valid = false;
    m_last_ea_stack = false;
    m_rip_reg_pos = static_cast<usize>(-1);
    m_field.straight = false;
    for (const FieldAccessPlan::Arm& arm : m_field.arms) {
        const usize begin = m_code_buf.size();
        // In a very long block only CBNZ reaches. Asking the whole byte is
        // always right, and slower on a page that only holds code.
        const bool bit_test = arm.bit_test && begin - arm.branch_pos < (usize{1} << 13);
        m_code_buf[arm.branch_pos] = bit_test
            ? tbnz(kCheck, kLinearCheckMixedReadBit,
                   cold_branch_disp(arm.branch_pos, begin, 14, "field access"))
            : cbnz_x(kCheck, cold_branch_disp(arm.branch_pos, begin, 19, "field access"));
        m_xmm_cache = arm.xmm_live;
        u8 address = arm.base;
        if (arm.disp != 0) {
            address = arm.address;
            emit(add_x_imm(address, arm.base, static_cast<u32>(arm.disp)));
        }
        const usize stubs = m_cold_mem_stubs.size();
        const u32 helper = helper_off_for_width(arm.store, arm.width);
        if (arm.store) emit_linear64_store_checked(arm.value, address, arm.width, helper);
        else emit_linear64_load_checked(arm.value, address, arm.width, helper);
        // What the hot access knew of the flags and the XMM registers.
        for (usize i = stubs; i < m_cold_mem_stubs.size(); ++i) {
            ColdMemStub& stub = m_cold_mem_stubs[i];
            stub.spill_nzcv = arm.spill_nzcv;
            stub.restore_nzcv_on_raise = arm.restore_nzcv;
            stub.nzcv_kind_on_raise = arm.nzcv_kind;
            stub.xmm_flush = static_cast<u16>(
                stub.xmm_flush |
                ((arm.xmm_flush | xmm_dse_dirty_at(arm.branch_pos)) & stub.xmm_cache_live));
        }
        if (arm.restore_index) {
            emit(lsr_x_imm(kIndex, arm.base, static_cast<u8>(kLinearHostPageShift)));
        }
        if (arm.restore_host) {
            emit(add_x(kHost, REG_LINEAR_BASE, arm.base));
            if (arm.host_disp != 0) {
                emit(add_x_imm(kHost, kHost, static_cast<u32>(arm.host_disp)));
            }
        }
        const usize back = m_code_buf.size();
        emit(b_imm(cold_branch_disp(back, arm.return_pos, 26, "field access resume")));
        m_cold_arm_ranges.push_back({begin, m_code_buf.size(), arm.owner});
        m_lean_variant_ranges.push_back({begin, m_code_buf.size(), arm.owner});
    }
    m_field.arms.clear();
    m_field.forget();
    m_xmm_cache = saved_xmm;
    m_last_ea_stack = saved_stack;
    m_esp_frame_live = saved_esp;
    m_flags.stub_spill_nzcv = saved_spill;
    m_rip_reg_pos = saved_rip_pos;
}

}  // namespace vitreo::cpu::jit
