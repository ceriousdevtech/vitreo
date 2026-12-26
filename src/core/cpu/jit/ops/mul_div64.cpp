// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo JIT -- 64-bit block lowering: multiply and divide. The IMUL r32
// forms inside a 64-bit block, and IMUL/MUL/DIV/IDIV 64-bit.
//
// One family of compile_64bit's opcode space, split out of ops/ops64.cpp
// (ADR-0006 step 3) as pure code motion: the case arms are verbatim.
// compile_64bit (ops/ops64.cpp) owns the dispatch chain; see the
// declaration in jit_compiler.hpp for the nullopt / false / true contract.

#include "ops64_internal.hpp"

namespace vitreo::cpu::jit {

std::vector<JitCompiler::ColdArmEntry>
JitCompiler::emit_checked_native_divide64(bool signed_divide, u8 divisor) {
    constexpr u8 rax = static_cast<u8>(RegIndex::RAX);
    constexpr u8 rdx = static_cast<u8>(RegIndex::RDX);
    std::vector<ColdArmEntry> slow_entries;
    slow_entries.reserve(signed_divide ? 3 : 2);
    const auto branch_to_slow = [&](u8 reg, bool on_zero) {
        slow_entries.push_back({m_code_buf.size(), [reg, on_zero](i32 disp) {
            return on_zero ? arm64::cbz_x(reg, disp) : arm64::cbnz_x(reg, disp);
        }});
        emit(0);
    };
    branch_to_slow(divisor, true);
    const u8 low_pin = pinned_gpr64(rax);
    const u8 high_pin = pinned_gpr64(rdx);
    const u8 low = low_pin == 0xFF ? REG_SCRATCH2 : low_pin;
    const u8 high = high_pin == 0xFF ? REG_SCRATCH3 : high_pin;
    if (low_pin == 0xFF) emit_load_gpr64(low, rax);
    if (high_pin == 0xFF) emit_load_gpr64(high, rdx);
    if (signed_divide) {
        // RDX must be the sign extension of RAX. SDIV does not trap on
        // INT64_MIN / -1, so check that pair before committing anything.
        emit(arm64::eor_x_asr(REG_SCRATCH0, high, low, 63));
        branch_to_slow(REG_SCRATCH0, false);
        // (low ^ INT64_MIN) | ~divisor is zero only for that pair.
        emit(arm64::eor_x_imm(REG_SCRATCH0, low, u64{1} << 63));
        emit(arm64::orn_x(REG_SCRATCH0, REG_SCRATCH0, divisor));
        branch_to_slow(REG_SCRATCH0, true);
        emit(arm64::sdiv_x(REG_SCRATCH4, low, divisor));
    } else {
        branch_to_slow(high, false);
        emit(arm64::udiv_x(REG_SCRATCH4, low, divisor));
    }
    // Consume the original low half and divisor before replacing RAX.
    emit(arm64::msub_x(high, REG_SCRATCH4, divisor, low));
    emit_store_gpr64(REG_SCRATCH4, rax);
    emit_store_gpr64(high, rdx);
    return slow_entries;
}

// nullopt means "not one of mine", so compile_64bit tries the next family.
// `break` means what it meant before the split: run the end-of-block tail
// and report success.
std::optional<bool> JitCompiler::compile_mul_div64(
    const DecodedInstruction& instr, u64 instr_rip, u64 next_rip,
    bool is_last) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    (void)op0; (void)op1;

    switch (instr.opcode) {

    // ========================================================================
    // IMUL r32, r/m32 (and 3-operand imm forms) inside a 64-bit block.
    // Register source only; memory source falls back. Mirrors compile_mul_div
    // (FlagOp::Imul32: flag_src = full signed 64-bit product for CF/OF).
    // ========================================================================
    case Opcode::IMUL_R32_RM32: {
        // The r/m operand may be memory (Intel SDM Vol. 2 IMUL, 0F AF /r).
        // Declining it here sent every `imul r32, [mem]` to the interpreter.
        if (is_register_operand(op1.type)) {
            emit_load_gpr32(REG_SCRATCH1, op1.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH4, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
            emit_guest_load32(REG_SCRATCH1, REG_SCRATCH4);
        }
        emit_load_gpr32(REG_SCRATCH0, op0.reg);
        emit(arm64::smull(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_store_gpr32(REG_SCRATCH0, op0.reg);
        // Within-block liveness may prove this record dead (flag_liveness.cpp,
        // the IMUL rule): a register-only full writer replaces it first.
        if (!m_omit_lazy_current) {
            u32 op_off = flag_op_offset();
            emit_mov_imm32(REG_SCRATCH3,
                           static_cast<u32>(CpuState::FlagOp::Imul32));
            emit(arm64::strb_uoff(REG_SCRATCH3, REG_CPU_STATE, op_off));
            emit_clear_cf_overlay();
            u32 src_off = flag_src_offset();
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE, src_off >> 3));
        }
        break;
    }

    case Opcode::IMUL_R32_RM32_IMM32:
    case Opcode::IMUL_R32_RM32_IMM8: {
        // Same as the 64-bit three-operand form below, which has always
        // handled a memory r/m. Measured: `imul r32, [mem], imm` was the
        // single most-delegated instruction in a browser renderer --
        // 37,458,519 interpreter round trips, 12.2% of all delegated
        // instructions -- purely because this arm declined memory.
        if (is_register_operand(op1.type)) {
            emit_load_gpr32(REG_SCRATCH0, op1.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH4, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
            emit_guest_load32(REG_SCRATCH0, REG_SCRATCH4);
        }
        emit_mov_imm32(REG_SCRATCH1,
                       static_cast<u32>(instr.operands[2].imm));
        emit(arm64::smull(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_store_gpr32(REG_SCRATCH0, op0.reg);
        // Within-block liveness may prove this record dead (flag_liveness.cpp,
        // the IMUL rule): a register-only full writer replaces it first.
        if (!m_omit_lazy_current) {
            u32 op_off = flag_op_offset();
            emit_mov_imm32(REG_SCRATCH3,
                           static_cast<u32>(CpuState::FlagOp::Imul32));
            emit(arm64::strb_uoff(REG_SCRATCH3, REG_CPU_STATE, op_off));
            emit_clear_cf_overlay();
            u32 src_off = flag_src_offset();
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE, src_off >> 3));
        }
        break;
    }

    // ========================================================================
    // IMUL 64-bit -- two-operand and three-operand forms.
    //
    // Lazy flag convention (FlagOp::Imul64):
    //   flag_src = SMULH result (high 64 bits of signed product)
    //   flag_dst = MUL result   (low 64 bits)
    // Materialization: CF=OF=1 if hi != sign_extension(lo).
    // ========================================================================

    // IMUL R64, R/M64  -- two-operand: dst = dst * src
    case Opcode::IMUL_R64_RM64: {
        if (is_register_operand(op1.type)) {
            emit_load_gpr64(REG_SCRATCH0, op0.reg);
            emit_load_gpr64(REG_SCRATCH1, op1.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH2, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH2, instr, op1);
            emit_guest_load64(REG_SCRATCH1, REG_SCRATCH2);
            emit_load_gpr64(REG_SCRATCH0, op0.reg);
        }
        emit(arm64::smulh(REG_CALL_TMP, REG_SCRATCH0, REG_SCRATCH1));
        emit(arm64::mul_x(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_set_lazy_flags64(CpuState::FlagOp::Imul64, REG_CALL_TMP, REG_SCRATCH0);
        emit_store_gpr64(REG_SCRATCH0, op0.reg);
        break;
    }

    // IMUL R64, R/M64, IMM8 / IMM32  -- three-operand: dst = src * imm
    case Opcode::IMUL_R64_RM64_IMM8:
    case Opcode::IMUL_R64_RM64_IMM32: {
        if (is_register_operand(op1.type)) {
            emit_load_gpr64(REG_SCRATCH0, op1.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH2, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH2, instr, op1);
            emit_guest_load64(REG_SCRATCH0, REG_SCRATCH2);
        }
        emit_mov_imm64(REG_SCRATCH1, instr.operands[2].imm);
        emit(arm64::smulh(REG_CALL_TMP, REG_SCRATCH0, REG_SCRATCH1));
        emit(arm64::mul_x(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_set_lazy_flags64(CpuState::FlagOp::Imul64, REG_CALL_TMP, REG_SCRATCH0);
        emit_store_gpr64(REG_SCRATCH0, op0.reg);
        break;
    }

    // MUL r/m64 -- unsigned RDX:RAX := RAX * SRC. Intel SDM Vol. 2, MUL:
    // CF and OF are set iff the high half is nonzero; the other status flags
    // are undefined and take the values Intel processors give them (FlagOp::Mul64).
    //
    // Load SRC before RAX. A checked memory load may call a host helper and
    // clobber caller-saved ARM registers; the former native lowering loaded
    // RAX first and therefore corrupted memory-source products on that path.
    // IMUL r/m64 (0xF7 /5) -- signed RAX * SRC -> RDX:RAX.
    //
    // This had NO JIT lowering at all, so every one delegated to the
    // interpreter. It is not rare: it is the one-operand form the compiler
    // emits for signed division by a constant (magic-number multiply, take the
    // high half, shift), so .NET's clrjit runs it constantly -- the last
    // instruction the interpreter saw before coreclr's failure was exactly
    // `48 f7 e9` = imul rcx.
    //
    // Signed, so SMULH/MUL rather than MUL_RM64's UMULH/MUL. CF and OF are set
    // when the full 128-bit product does not sign-extend from the low 64 bits,
    // i.e. high != (low >> 63) -- NOT "high != 0", which is the unsigned test
    // and would report overflow for every negative result.
    case Opcode::IMUL_RM64: {
        if (is_register_operand(op0.type)) {
            emit_load_gpr64(REG_SCRATCH1, op0.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH2, op0.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH2, instr, op0);
            emit_guest_load64(REG_SCRATCH1, REG_SCRATCH2);
        }

        emit_load_gpr64(REG_SCRATCH0, static_cast<u8>(RegIndex::RAX));
        // High half FIRST: MUL overwrites the multiplicand register.
        emit(arm64::smulh(REG_CALL_TMP, REG_SCRATCH0, REG_SCRATCH1));
        emit(arm64::mul_x(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_store_gpr64(REG_SCRATCH0, static_cast<u8>(RegIndex::RAX));
        emit_store_gpr64(REG_CALL_TMP, static_cast<u8>(RegIndex::RDX));

        // Lazy record: FlagOp::Imul64 reads flag_src = HIGH, flag_dst = LOW and
        // computes cf = high != (low >> 63). ZF/SF/PF/AF are architecturally
        // undefined for IMUL, and the lazy op owns them.
        {
            const u32 op_off = flag_op_offset();
            emit_mov_imm32(REG_SCRATCH3,
                           static_cast<u32>(CpuState::FlagOp::Imul64));
            emit(arm64::strb_uoff(REG_SCRATCH3, REG_CPU_STATE, op_off));
            emit_clear_cf_overlay();
            emit(arm64::str_x_uoff(REG_CALL_TMP, REG_CPU_STATE,
                                   flag_src_offset() >> 3));
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                                   flag_dst_offset() >> 3));
        }
        m_flags.nzcv = NzcvState::None;
        break;
    }

    case Opcode::MUL_RM64: {
        if (is_register_operand(op0.type)) {
            emit_load_gpr64(REG_SCRATCH1, op0.reg);
        } else {
            emit_compute_ea64(REG_SCRATCH2, op0.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH2, instr, op0);
            emit_guest_load64(REG_SCRATCH1, REG_SCRATCH2);
        }

        emit_load_gpr64(REG_SCRATCH0, static_cast<u8>(RegIndex::RAX));
        emit(arm64::umulh(REG_CALL_TMP, REG_SCRATCH0, REG_SCRATCH1));
        emit(arm64::mul_x(REG_SCRATCH0, REG_SCRATCH0, REG_SCRATCH1));
        emit_store_gpr64(REG_SCRATCH0, static_cast<u8>(RegIndex::RAX));
        emit_store_gpr64(REG_CALL_TMP, static_cast<u8>(RegIndex::RDX));

        // Lazy record: FlagOp::Mul64 reads flag_src = HIGH, flag_dst = LOW
        // (CF = OF = high != 0, SF/PF from the low half, ZF = AF = 0).
        {
            emit_mov_imm32(REG_SCRATCH3,
                           static_cast<u32>(CpuState::FlagOp::Mul64));
            emit(arm64::strb_uoff(REG_SCRATCH3, REG_CPU_STATE, flag_op_offset()));
            emit_clear_cf_overlay();
            emit(arm64::str_x_uoff(REG_CALL_TMP, REG_CPU_STATE,
                                   flag_src_offset() >> 3));
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                                   flag_dst_offset() >> 3));
        }
        m_flags.nzcv = NzcvState::None;
        break;
    }

    // Intel SDM Vol. 2, DIV/IDIV r/m64: fetch the divisor before writing
    // either half. A wider dividend, zero divisor, or signed overflow goes
    // to the checked helper with the original registers and divisor.
    case Opcode::DIV_RM64:
    case Opcode::IDIV_RM64: {
        const bool signed_divide = instr.opcode == Opcode::IDIV_RM64;
        u8 divisor = REG_SCRATCH1;
        if (is_register_operand(op0.type)) {
            const u8 pin = pinned_gpr64(op0.reg);
            if (pin == 0xFF) emit_load_gpr64(divisor, op0.reg);
            else divisor = pin;
        } else {
            emit_compute_ea64(REG_SCRATCH2, op0.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH2, instr, op0);
            emit_guest_load64(REG_SCRATCH1, REG_SCRATCH2);
        }

        defer_cold_arm(emit_checked_native_divide64(signed_divide, divisor),
                       [this, instr_rip, signed_divide, divisor]() {
            const auto helper = signed_divide ? &jit_idiv_rm64 : &jit_div_rm64;
            emit(arm64::mov_x(0, REG_CPU_STATE));
            if (divisor != REG_SCRATCH1) emit(arm64::mov_x(REG_SCRATCH1, divisor));
            emit_host_addr_imm64(16, static_cast<i64>(reinterpret_cast<uintptr_t>(helper)));
            emit_helper_blr();
            const usize success_branch = m_code_buf.size();
            emit(0); // CBZ W0, success
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit_mov_imm64(1, static_cast<i64>(instr_rip));
            emit_host_addr_imm64(16, static_cast<i64>(reinterpret_cast<uintptr_t>(
                                  &jit_raise_divide_error)));
            emit_helper_blr();
            emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE, jit_iters_offset() >> 2));
            emit_epilogue(JitExecResult::Continue);
            m_code_buf[success_branch] = arm64::cbz_w(
                0, static_cast<i32>(m_code_buf.size() - success_branch) * 4);
        }, /*semantic_helper=*/false);
        break;
    }

    default: return std::nullopt;
    }

    finish_op64_block(next_rip, is_last);
    return true;
}

}  // namespace vitreo::cpu::jit
