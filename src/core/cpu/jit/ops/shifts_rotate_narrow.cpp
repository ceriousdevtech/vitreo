// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo JIT -- ROL / ROR r/m8 and r/m16 (imm8 / 1 / CL).
//
// One family of compile_shifts' opcode space, split out of ops/shifts.cpp
// (ADR-0006 step 3) as pure code motion: the case arms are verbatim.
// compile_shifts (ops/shifts.cpp) owns the dispatch chain and the shared
// is_last tail; see the declaration in jit_compiler_lowering.hpp for the
// nullopt / true contract.

#include "../jit_helpers.hpp"
#include "core/cpu/rotate_flags.hpp"

namespace vitreo::cpu::jit {

namespace {

struct RotateOfBits {
    u8 msb;
    u8 other;
};

// Where a rotate by `count` puts the original operand's MSB and its OF
// partner (bit bits-2 for ROL, bit 0 for ROR). ROR by e: result bit j =
// original bit (j + e) % bits, so the original MSB sits at (bits - 1 - e) and
// its bit 0 at (bits - e). ROL by e: result bit j = original bit (j - e), so
// the original MSB sits at (bits - 1 + e) and its bit bits-2 at
// (bits - 2 + e). For e == 1 these are the SDM's count-of-one bits of the
// result.
RotateOfBits rotate_of_bits(bool is_rol, u8 bits, u8 count) {
    const u32 n = bits;
    const u32 e = count % n;
    return {static_cast<u8>(is_rol ? (n - 1 + e) % n : (2 * n - 1 - e) % n),
            static_cast<u8>(is_rol ? (n - 2 + e) % n : (n - e) % n)};
}

} // namespace

void JitCompiler::emit_rotate_of_overlay_w(bool is_rol, u8 bits, u8 count) {
    const RotateOfBits of = rotate_of_bits(is_rol, bits, count);
    emit(arm64::movz_w(4, 0x800));
    emit(0x8A240063u);   // BIC X3, X3, X4   (clear OF, bit 11)
    emit(arm64::ubfx_w(2, REG_SCRATCH0, of.msb, 1));
    emit(arm64::ubfx_w(4, REG_SCRATCH0, of.other, 1));
    emit(0x4A020084u);   // EOR W4, W4, W2
    emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
    emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE, of_overlay_offset()));
    emit(0x53155084u);   // LSL W4, W4, #11
    emit(0xAA040063u);   // ORR X3, X3, X4
}

void JitCompiler::emit_rotate_flag_pack(u8 cf_src, u8 cf_bit, bool writes_of,
                                        u8 of_src, u8 of_hi, u8 of_lo) {
    emit(arm64::ubfx_x(REG_CALL_TMP, cf_src, cf_bit, 1));
    if (!writes_of) return;
    emit(arm64::ubfx_x(REG_SCRATCH2, of_src, of_hi, 1));
    emit(arm64::ubfx_x(REG_SCRATCH4, of_src, of_lo, 1));
    emit(arm64::eor_w(REG_SCRATCH4, REG_SCRATCH4, REG_SCRATCH2));
    emit(arm64::orr_w_lsl(REG_CALL_TMP, REG_CALL_TMP, REG_SCRATCH4, 1));
}

void JitCompiler::emit_rotate_imm_flag_pack(bool is_rol, u8 bits, u8 count,
                                            bool writes_of) {
    const RotateOfBits of = rotate_of_bits(is_rol, bits, count);
    emit_rotate_flag_pack(REG_SCRATCH0, is_rol ? 0 : static_cast<u8>(bits - 1),
                          writes_of, REG_SCRATCH0, of.msb, of.other);
}

void JitCompiler::emit_rotate_flag_commit(bool writes_of) {
    const u32 rf_off = cpu_rflags_offset();
    emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
    emit(arm64::bfi_x(REG_SCRATCH3, REG_CALL_TMP, 0, 1));
    if (writes_of) {
        emit(arm64::lsr_w_imm(REG_SCRATCH4, REG_CALL_TMP, 1));
        emit(arm64::bfi_x(REG_SCRATCH3, REG_SCRATCH4, 11, 1));
    }
    emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
    // Overlay encoding: 1 = forced 0, 2 = forced 1.
    if (writes_of) {
        emit(arm64::and_w_imm(REG_SCRATCH1, REG_CALL_TMP, 0x1));
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH1, 1));
    } else {
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_CALL_TMP, 1));
    }
    emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE, cf_overlay_offset()));
    if (!writes_of) return;
    emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
    emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE, of_overlay_offset()));
}

void JitCompiler::emit_rotate_flag_commit_counted() {
    emit(arm64::lsr_x_imm(REG_SCRATCH4, REG_CALL_TMP, 32));
    const usize cbz_pos = m_code_buf.size();
    emit(0u);  // CBZ W4, past the commit
    emit_rotate_flag_commit(true);
    m_code_buf[cbz_pos] = arm64::cbz_w(
        REG_SCRATCH4, static_cast<i32>((m_code_buf.size() - cbz_pos) * 4));
}

void JitCompiler::compile_rotate_rm16_imm(const DecodedInstruction& instr,
                                          u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    const bool is_rol =
        (instr.opcode == Opcode::ROL_RM16_IMM8 ||
         instr.opcode == Opcode::ROL_RM16_1);
    u8 shift = (instr.opcode == Opcode::ROR_RM16_1 ||
                instr.opcode == Opcode::ROL_RM16_1)
                   ? 1 : static_cast<u8>(op1.imm & 31);
    if (shift == 0) return;

    bool is_mem = !is_register_operand(op0.type);
    if (is_mem) {
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_load16(REG_SCRATCH0, REG_SCRATCH2);
    } else {
        emit_load_gpr16(REG_SCRATCH0, op0.reg);
    }
    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 16));
    if (is_rol) {
        u8 ror_amount = static_cast<u8>((32 - shift) & 31);
        emit(arm64::ror_w_imm(REG_SCRATCH0, REG_SCRATCH0, ror_amount));
    } else {
        emit(arm64::ror_w_imm(REG_SCRATCH0, REG_SCRATCH0, shift));
    }
    emit(arm64::uxth_w(REG_SCRATCH0, REG_SCRATCH0));

    const bool writes_of =
        shift == 1 || rotate_memory_immediate_writes_of(instr);
    if (is_mem) {
        emit_rotate_imm_flag_pack(is_rol, 16, shift, writes_of);
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_store16(REG_SCRATCH0, REG_SCRATCH2);
        emit_rotate_flag_commit(writes_of);
        return;
    }

    {
        u32 rf_off = cpu_rflags_offset();
        emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit(arm64::movz_w(4, 1));
        emit(0x8A240063u);   // BIC X3, X3, X4
        if (is_rol) {
            // CF = bit 0 of result.
            emit(arm64::and_w_imm(REG_SCRATCH4, REG_SCRATCH0, 0x1));
        } else {
            // CF = bit 15 of result.
            emit(0x530F3C04u); // UBFX W4, W0, #15, #1
        }
        emit(0xAA040063u);   // ORR X3, X3, X4
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              cf_overlay_offset()));

        if (writes_of) {
            emit_rotate_of_overlay_w(is_rol, 16, shift);
        }
        emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
    }

    emit_store_gpr16(REG_SCRATCH0, op0.reg);
}

void JitCompiler::compile_rotate_rm16_cl(const DecodedInstruction& instr,
                                         u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const bool is_rol = (instr.opcode == Opcode::ROL_RM16_CL);
    bool is_mem = !is_register_operand(op0.type);

    // A memory destination is written back even at a zero count (the
    // interpreter's order); only its flag commit is skipped.
    u32 cbz_idx = 0;
    if (!is_mem) {
        emit_load_gpr32(REG_SCRATCH1,
                         static_cast<u8>(cpu::RegIndex::RCX));
        emit(arm64::and_w_imm(8, REG_SCRATCH1, 0x1F)); // AND W8, W1, #0x1F
        cbz_idx = static_cast<u32>(m_code_buf.size());
        emit(0);  // CBZ W8, end
    }

    if (is_mem) {
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_load16(REG_SCRATCH0, REG_SCRATCH2);
    } else {
        emit_load_gpr16(REG_SCRATCH0, op0.reg);
    }
    emit_load_gpr32(REG_SCRATCH1,
                     static_cast<u8>(cpu::RegIndex::RCX));
    emit(arm64::and_w_imm(8, REG_SCRATCH1, 0x1F));

    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 16));
    if (is_rol) {
        emit(0x4B0103E1u); // SUB W1, WZR, W1 (NEG W1, W1)
    }
    // The (replicated) operand rotated by exactly one, for OF: by CL,
    // Intel processors give OF the count-of-1 value for the ORIGINAL
    // operand whatever the nonzero count is
    // (scalar_insn_checksum_probe --all-flags).
    emit(arm64::ror_w_imm(REG_EA_TMP, REG_SCRATCH0, is_rol ? 31 : 1));
    emit(arm64::rorv_w(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
    emit(arm64::uxth_w(REG_SCRATCH0, REG_SCRATCH0));

    if (is_mem) {
        emit_rotate_flag_pack(REG_SCRATCH0, is_rol ? 0 : 15, true,
                              REG_EA_TMP, 15, is_rol ? 0 : 14);
        emit(arm64::bfi_x(REG_CALL_TMP, 8, 32, 5));
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_store16(REG_SCRATCH0, REG_SCRATCH2);
        emit_rotate_flag_commit_counted();
        return;
    } else {
        u32 rf_off = cpu_rflags_offset();
        emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit(arm64::movz_w(4, 1));
        emit(0x8A240063u);
        if (is_rol) {
            emit(arm64::and_w_imm(4, REG_SCRATCH0, 0x1));
        } else {
            emit(0x530F3C04u); // UBFX W4, W0, #15, #1
        }
        emit(0xAA040063u);
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              cf_overlay_offset()));

        emit(arm64::movz_w(4, 0x800));
        emit(0x8A240063u);
        emit(arm64::ubfx_x(2, REG_EA_TMP, 15, 1));
        if (is_rol) {
            emit(arm64::and_w_imm(4, REG_EA_TMP, 0x1));
        } else {
            emit(arm64::ubfx_x(4, REG_EA_TMP, 14, 1));
        }
        emit(0x4A020084u); // EOR W4, W4, W2
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              of_overlay_offset()));
        emit(0x53155084u);
        emit(0xAA040063u);
        emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit_store_gpr16(REG_SCRATCH0, op0.reg);
    }

    {
        u32 skip_target = static_cast<u32>(m_code_buf.size());
        i32 off_bytes =
            static_cast<i32>(skip_target - cbz_idx) * 4;
        m_code_buf[cbz_idx] = arm64::cbz_w(8, off_bytes);
    }
}

void JitCompiler::compile_rotate_rm8_imm(const DecodedInstruction& instr,
                                         u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    const bool is_rol =
        (instr.opcode == Opcode::ROL_RM8_IMM8 ||
         instr.opcode == Opcode::ROL_RM8_1);
    u8 shift = (instr.opcode == Opcode::ROR_RM8_1 ||
                instr.opcode == Opcode::ROL_RM8_1)
                   ? 1 : static_cast<u8>(op1.imm & 31);
    if (shift == 0) return;

    bool is_mem = !is_register_operand(op0.type);
    if (is_mem) {
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_load8(REG_SCRATCH0, REG_SCRATCH2);
    } else {
        emit_load_gpr8(REG_SCRATCH0, op0.reg, instr.prefixes.has_rex());
    }
    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 8));
    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 16));
    if (is_rol) {
        u8 ror_amount = static_cast<u8>((32 - shift) & 31);
        emit(arm64::ror_w_imm(REG_SCRATCH0, REG_SCRATCH0, ror_amount));
    } else {
        emit(arm64::ror_w_imm(REG_SCRATCH0, REG_SCRATCH0, shift));
    }
    emit(arm64::uxtb_w(REG_SCRATCH0, REG_SCRATCH0));

    const bool writes_of =
        shift == 1 || rotate_memory_immediate_writes_of(instr);
    if (is_mem) {
        emit_rotate_imm_flag_pack(is_rol, 8, shift, writes_of);
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_store8(REG_SCRATCH0, REG_SCRATCH2);
        emit_rotate_flag_commit(writes_of);
        return;
    }

    {
        u32 rf_off = cpu_rflags_offset();
        emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit(arm64::movz_w(4, 1));
        emit(0x8A240063u);   // BIC X3, X3, X4
        if (is_rol) {
            // CF = bit 0 of result.
            emit(arm64::and_w_imm(REG_SCRATCH4, REG_SCRATCH0, 0x1));
        } else {
            // CF = bit 7 of result.
            emit(0x53071C04u); // UBFX W4, W0, #7, #1
        }
        emit(0xAA040063u);   // ORR X3, X3, X4
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              cf_overlay_offset()));

        if (writes_of) {
            emit_rotate_of_overlay_w(is_rol, 8, shift);
        }
        emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
    }

    emit_store_gpr8(REG_SCRATCH0, op0.reg, instr.prefixes.has_rex());
}

void JitCompiler::compile_rotate_rm8_cl(const DecodedInstruction& instr,
                                        u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const bool is_rol = (instr.opcode == Opcode::ROL_RM8_CL);
    bool is_mem = !is_register_operand(op0.type);

    // A memory destination is written back even at a zero count (the
    // interpreter's order); only its flag commit is skipped.
    u32 cbz_idx = 0;
    if (!is_mem) {
        emit_load_gpr32(REG_SCRATCH1,
                         static_cast<u8>(cpu::RegIndex::RCX));
        emit(arm64::and_w_imm(8, REG_SCRATCH1, 0x1F)); // AND W8, W1, #0x1F
        cbz_idx = static_cast<u32>(m_code_buf.size());
        emit(0);  // CBZ W8, end
    }

    if (is_mem) {
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_load8(REG_SCRATCH0, REG_SCRATCH2);
    } else {
        emit_load_gpr8(REG_SCRATCH0, op0.reg, instr.prefixes.has_rex());
    }
    emit_load_gpr32(REG_SCRATCH1,
                     static_cast<u8>(cpu::RegIndex::RCX));
    emit(arm64::and_w_imm(8, REG_SCRATCH1, 0x1F));

    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 8));
    emit(arm64::orr_w_lsl(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH0, 16));
    if (is_rol) {
        emit(0x4B0103E1u); // SUB W1, WZR, W1 (NEG W1, W1)
    }
    // The (replicated) operand rotated by exactly one, for OF: by CL,
    // Intel processors give OF the count-of-1 value for the ORIGINAL
    // operand whatever the nonzero count is
    // (scalar_insn_checksum_probe --all-flags).
    emit(arm64::ror_w_imm(REG_EA_TMP, REG_SCRATCH0, is_rol ? 31 : 1));
    emit(arm64::rorv_w(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
    emit(arm64::uxtb_w(REG_SCRATCH0, REG_SCRATCH0));

    if (is_mem) {
        emit_rotate_flag_pack(REG_SCRATCH0, is_rol ? 0 : 7, true,
                              REG_EA_TMP, 7, is_rol ? 0 : 6);
        emit(arm64::bfi_x(REG_CALL_TMP, 8, 32, 5));
        emit_compute_ea(REG_SCRATCH2, op0.mem, next_rip);
        emit_guest_store8(REG_SCRATCH0, REG_SCRATCH2);
        emit_rotate_flag_commit_counted();
        return;
    } else {
        u32 rf_off = cpu_rflags_offset();
        emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit(arm64::movz_w(4, 1));
        emit(0x8A240063u);
        if (is_rol) {
            emit(arm64::and_w_imm(4, REG_SCRATCH0, 0x1));
        } else {
            emit(0x53071C04u); // UBFX W4, W0, #7, #1
        }
        emit(0xAA040063u);
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              cf_overlay_offset()));

        emit(arm64::movz_w(4, 0x800));
        emit(0x8A240063u);
        emit(arm64::ubfx_x(2, REG_EA_TMP, 7, 1));
        if (is_rol) {
            emit(arm64::and_w_imm(4, REG_EA_TMP, 0x1));
        } else {
            emit(arm64::ubfx_x(4, REG_EA_TMP, 6, 1));
        }
        emit(0x4A020084u); // EOR W4, W4, W2
        emit(arm64::add_w_imm(REG_SCRATCH1, REG_SCRATCH4, 1));
        emit(arm64::strb_uoff(REG_SCRATCH1, REG_CPU_STATE,
                              of_overlay_offset()));
        emit(0x53155084u);
        emit(0xAA040063u);
        emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rf_off / 8));
        emit_store_gpr8(REG_SCRATCH0, op0.reg, instr.prefixes.has_rex());
    }

    {
        u32 skip_target = static_cast<u32>(m_code_buf.size());
        i32 off_bytes =
            static_cast<i32>(skip_target - cbz_idx) * 4;
        m_code_buf[cbz_idx] = arm64::cbz_w(8, off_bytes);
    }
}

std::optional<bool> JitCompiler::compile_shifts_rotate_narrow(
    const DecodedInstruction& instr, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    (void)op0; (void)op1;

    switch (instr.opcode) {

    // ---- ROL / ROR r/m16, imm8 / 1 ----
    // Duplicate low 16 into both halves then use 32-bit ROR (period 16).
    // Partial-flag: CF (and OF for count==1) only -- no FlagOp.
    case Opcode::ROR_RM16_IMM8:
    case Opcode::ROR_RM16_1:
    case Opcode::ROL_RM16_IMM8:
    case Opcode::ROL_RM16_1:
        compile_rotate_rm16_imm(instr, next_rip);
        break;

    // ---- ROL / ROR r/m16, CL ----
    case Opcode::ROR_RM16_CL:
    case Opcode::ROL_RM16_CL:
        compile_rotate_rm16_cl(instr, next_rip);
        break;

    // ---- ROL / ROR r/m8, imm8 / 1 ----
    // Replicate the byte across all four lanes then use 32-bit ROR (period 8).
    // Partial-flag: CF (and OF for count==1) only -- no FlagOp.
    case Opcode::ROR_RM8_IMM8:
    case Opcode::ROR_RM8_1:
    case Opcode::ROL_RM8_IMM8:
    case Opcode::ROL_RM8_1:
        compile_rotate_rm8_imm(instr, next_rip);
        break;

    // ---- ROL / ROR r/m8, CL ----
    case Opcode::ROR_RM8_CL:
    case Opcode::ROL_RM8_CL:
        compile_rotate_rm8_cl(instr, next_rip);
        break;

    default: return std::nullopt;
    }

    return true;
}

} // namespace vitreo::cpu::jit
