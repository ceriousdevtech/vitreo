// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo JIT -- the SSE4.1/4.2 forms lowered through a C++ helper into
// exec_sse4_ops: PCMPISTRI/M, PCMPESTRI/M, PHMINPOSUW, DPPS, DPPD and
// MPSADBW.
//
// One family of compile_sse's legacy SSE opcode space, split out of
// ops/sse.cpp (ADR-0006 step 3) as pure code motion: the case arms are
// verbatim. compile_sse (ops/sse.cpp) owns the dispatch chain and the
// shared end-of-instruction tail; see the declaration in jit_compiler.hpp
// for the nullopt / false / true contract.

#include "sse_internal.hpp"

namespace vitreo::cpu::jit {

// Intel SDM Vol. 2 PCMPISTRI/PCMPISTRM/PCMPESTRI/PCMPESTRM: packed string
// compare. Aggregation, implicit/explicit lengths, ECX/XMM0, and the
// non-standard CF/ZF/SF/OF/AF/PF writes live in exec_sse4_ops. PCMPESTR*
// reads EAX/EDX as lengths, so a memory EA is parked in RBX, never RAX.
// packed: kind[1:0] dst_xmm[5:2] imm8[15:8] is_mem[16]
extern "C" void jit_pcmpxstrx(CpuState* cpu, GuestMemory* mem,
                              u64 src2, u32 packed) noexcept {
    if (cpu == nullptr || mem == nullptr) {
        return;
    }

    static constexpr Opcode kOps[4] = {
        Opcode::PCMPISTRI_XMM_XMMM128_IMM8,
        Opcode::PCMPISTRM_XMM_XMMM128_IMM8,
        Opcode::PCMPESTRI_XMM_XMMM128_IMM8,
        Opcode::PCMPESTRM_XMM_XMMM128_IMM8,
    };

    const u32 kind = packed & 3u;
    const u8 dst_xmm = static_cast<u8>((packed >> 2) & 15u);
    const u8 imm = static_cast<u8>(packed >> 8);
    const bool is_mem = (packed & (1u << 16)) != 0;
    const bool from_vex = (packed & (1u << 17)) != 0;

    DecodedInstruction di{};
    di.opcode = kOps[kind];
    di.operands[0] = Operand::make_reg(OperandType::Reg128, dst_xmm);
    di.operands[2] = Operand::make_imm(OperandType::Imm8, imm);
    di.operand_count = 3;

    constexpr u8 kEaReg = static_cast<u8>(RegIndex::RBX);
    u64 saved_rbx = 0;
    if (is_mem) {
        saved_rbx = cpu->gpr.get64(kEaReg);
        cpu->gpr.set64(kEaReg, src2);
        MemoryOperand mop{};
        mop.base = kEaReg;
        di.operands[1] = Operand::make_mem(OperandType::Mem128, mop);
    } else {
        di.operands[1] = Operand::make_reg(OperandType::Reg128,
                                           static_cast<u8>(src2 & 15u));
    }

    ExecContext ctx{*cpu, *mem};
    ctx.vex_origin = from_vex;
    const ExecResult result = ::vitreo::cpu::ops::exec_sse4_ops(ctx, di);
    // PCMPxSTRx writes CF/ZF/SF/OF/AF/PF. exec_sse4_ops stores them in
    // rflags; drop the prior lazy op so a later Jcc does not revive it.
    cpu->set_flag_op(CpuState::FlagOp::None);

    if (is_mem) {
        cpu->gpr.set64(kEaReg, saved_rbx);
    }

    if (result == ExecResult::Exception && !cpu->pending_raise.active) {
        auto& pending = cpu->pending_raise;
        pending.active = true;
        pending.from_helper = true;
        pending.code = 0xC0000005u;  // STATUS_ACCESS_VIOLATION
        pending.flags = 0;
        pending.num_args = 2;
        pending.args[0] = 0;
        pending.args[1] = is_mem ? src2 : 0;
    }
}

// Intel SDM Vol. 2 PHMINPOSUW / DPPS / DPPD / MPSADBW. Lane selection,
// tree reduction, and SAD windows live in exec_sse4_ops. Memory EA is
// parked in RBX, never RAX.
// packed: kind[1:0] dst_xmm[5:2] imm8[15:8] is_mem[16]
// kinds: 0 PHMINPOSUW, 1 DPPS, 2 DPPD, 3 MPSADBW
extern "C" void jit_sse41_op(CpuState* cpu, GuestMemory* mem,
                             u64 src2, u32 packed) noexcept {
    if (cpu == nullptr || mem == nullptr) {
        return;
    }

    static constexpr Opcode kOps[4] = {
        Opcode::PHMINPOSUW_XMM_XMMM128,
        Opcode::DPPS_XMM_XMMM128_IMM8,
        Opcode::DPPD_XMM_XMMM128_IMM8,
        Opcode::MPSADBW_XMM_XMMM128_IMM8,
    };

    const u32 kind = packed & 3u;
    const u8 dst_xmm = static_cast<u8>((packed >> 2) & 15u);
    const u8 imm = static_cast<u8>(packed >> 8);
    const bool is_mem = (packed & (1u << 16)) != 0;
    const bool from_vex = (packed & (1u << 17)) != 0;

    DecodedInstruction di{};
    di.opcode = kOps[kind];
    di.operands[0] = Operand::make_reg(OperandType::Reg128, dst_xmm);
    if (kind == 0) {
        di.operand_count = 2;
    } else {
        di.operands[2] = Operand::make_imm(OperandType::Imm8, imm);
        di.operand_count = 3;
    }

    constexpr u8 kEaReg = static_cast<u8>(RegIndex::RBX);
    u64 saved_rbx = 0;
    if (is_mem) {
        saved_rbx = cpu->gpr.get64(kEaReg);
        cpu->gpr.set64(kEaReg, src2);
        MemoryOperand mop{};
        mop.base = kEaReg;
        di.operands[1] = Operand::make_mem(OperandType::Mem128, mop);
    } else {
        di.operands[1] = Operand::make_reg(OperandType::Reg128,
                                           static_cast<u8>(src2 & 15u));
    }

    ExecContext ctx{*cpu, *mem};
    ctx.vex_origin = from_vex;
    const ExecResult result = ::vitreo::cpu::ops::exec_sse4_ops(ctx, di);
    // PHMINPOSUW / DPPS / DPPD / MPSADBW do not write EFLAGS. Clearing
    // flag_op here used to drop a live SUB/CMP so `SUB; DPPS; Jcc` took
    // stale ZF and could spin.

    if (is_mem) {
        cpu->gpr.set64(kEaReg, saved_rbx);
    }

    if (result == ExecResult::Exception && !cpu->pending_raise.active) {
        auto& pending = cpu->pending_raise;
        pending.active = true;
        pending.from_helper = true;
        pending.code = 0xC0000005u;  // STATUS_ACCESS_VIOLATION
        pending.flags = 0;
        pending.num_args = 2;
        pending.args[0] = 0;
        pending.args[1] = is_mem ? src2 : 0;
    }
}

// Intel SDM Vol. 2 DPPS/DPPD xmm, xmm/m128, imm8: the lanes imm8[7:4] names are
// multiplied, the others are +0.0; DPPS adds (t0+t1)+(t2+t3), DPPD t0+t1; the
// lanes imm8[3:0] names receive the sum, the others +0.0. Which of several
// NaNs comes back is silicon's (isa_corner_probe dpps_*): the odd lane first
// within a DPPS pair, the low pair first -- FPCR.AH returns the first operand.
// An unnamed lane multiplies 0 by 0, so it raises nothing.
// False (nothing emitted) outside the 64-bit XMM cache or without FPCR.AH.
bool JitCompiler::emit_sse_dot_product(const DecodedInstruction& instr, u8 imm,
                                       bool dbl, u64 next_rip) {
    if (!math::sse_alternate_nan_handling()) return false;
    const u8 dst = instr.operands[0].reg & 15;
    const auto source = xmm_cache_rm_source(instr, instr.operands[1], dst, dst, next_rip);
    if (!source) return false;
    const u8 vd = xmm_cache_source(dst);
    const u8 lanes = dbl ? 2 : 4;
    const u8 all = static_cast<u8>((1u << lanes) - 1u);
    const arm64::VSize vs = dbl ? arm64::VS_D : arm64::VS_S;
    const arm64::FSize fs = dbl ? arm64::FS_D : arm64::FS_S;
    const u8 in = static_cast<u8>((imm >> 4) & all);
    const u8 out = static_cast<u8>(imm & all);
    u8 a = vd;
    u8 b = *source;
    if (in != all) {
        emit(arm64::mov_v16b(2, a));
        emit(arm64::mov_v16b(3, b));
        a = 2;
        b = 3;
        for (u8 i = 0; i < lanes; ++i) {
            if ((in & (1u << i)) != 0) continue;
            emit(arm64::ins_v_gpr(2, i, 31, vs));
            emit(arm64::ins_v_gpr(3, i, 31, vs));
        }
    }
    emit(arm64::fmul_v(2, a, b, fs));
    if (!dbl) {
        emit(arm64::rev64_v4s(2, 2));       // t1 t0 t3 t2
        emit(arm64::faddp_v(2, 2, 2, fs));  // t1+t0, t3+t2, and again
    }
    emit(arm64::faddp_v(vd, 2, 2, fs));     // the sum in every lane
    for (u8 i = 0; i < lanes; ++i) {
        if ((out & (1u << i)) == 0) emit(arm64::ins_v_gpr(vd, i, 31, vs));
    }
    emit_xmm_wt_store(dst);
    xmm_cache_publish(dst);
    m_xmm_cache_aware = true;
    return true;
}

std::optional<bool> JitCompiler::compile_sse4_helper_ops(
    const DecodedInstruction& instr, u64 instr_rip, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    (void)op0; (void)op1; (void)instr_rip;

    switch (instr.opcode) {

    // Intel SDM Vol. 2 PCMPISTRI/M / PCMPESTRI/M: helper → exec_sse4_ops.
    case Opcode::PCMPISTRI_XMM_XMMM128_IMM8:
    case Opcode::PCMPISTRM_XMM_XMMM128_IMM8:
    case Opcode::PCMPESTRI_XMM_XMMM128_IMM8:
    case Opcode::PCMPESTRM_XMM_XMMM128_IMM8: {
        if (instr.operand_count < 3) {
            return false;
        }
        u32 kind = 0;
        switch (instr.opcode) {
        case Opcode::PCMPISTRM_XMM_XMMM128_IMM8: kind = 1; break;
        case Opcode::PCMPESTRI_XMM_XMMM128_IMM8: kind = 2; break;
        case Opcode::PCMPESTRM_XMM_XMMM128_IMM8: kind = 3; break;
        default: break;
        }
        const u8 dst_xmm = op0.reg & 15;
        const u8 imm = static_cast<u8>(instr.operands[2].imm);
        u32 packed = kind | (static_cast<u32>(dst_xmm) << 2)
                     | (static_cast<u32>(imm) << 8);

        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_MATERIALIZE >> 3));
        emit_helper_blr();

        if (is_memory_operand(op1.type)) {
            packed |= (1u << 16);
            // Bit 17 carries the guest encoding's VEX-ness across the helper
            // boundary. Without it the helper rebuilds a LEGACY-shaped
            // DecodedInstruction from a fixed opcode table, the interpreter
            // inside computes `aligned_form = true`, and a VEX form that
            // architecturally permits a misaligned operand raises #GP. Same
            // class of defect as the VPXOR fault that terminates a launcher, one layer
            // further out: there the bridge cleared prefixes.vex, here the
            // helper never had it.
            if (instr.prefixes.vex || m_current_original_vex)
                packed |= (1u << 17);
            emit_update_rip(instr_rip);
            emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
            emit(arm64::mov_x(2, REG_SCRATCH4));
        } else if (is_register_operand(op1.type)) {
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
            emit_mov_imm32(2, op1.reg & 15);
        } else {
            return false;
        }
        emit_mov_imm32(3, packed);
        EMIT_SSE_MEM_HELPER_CALL(jit_pcmpxstrx);
        emit_exit_if_pending_raise();
        break;
    }

    // Intel SDM Vol. 2 PHMINPOSUW / DPPS / DPPD / MPSADBW: helper → exec_sse4_ops.
    case Opcode::PHMINPOSUW_XMM_XMMM128:
    case Opcode::DPPS_XMM_XMMM128_IMM8:
    case Opcode::DPPD_XMM_XMMM128_IMM8:
    case Opcode::MPSADBW_XMM_XMMM128_IMM8: {
        u32 kind = 0;
        switch (instr.opcode) {
        case Opcode::DPPS_XMM_XMMM128_IMM8: kind = 1; break;
        case Opcode::DPPD_XMM_XMMM128_IMM8: kind = 2; break;
        case Opcode::MPSADBW_XMM_XMMM128_IMM8: kind = 3; break;
        default: break;
        }
        if (kind == 0) {
            if (instr.operand_count < 2) {
                return false;
            }
        } else if (instr.operand_count < 3) {
            return false;
        }
        const u8 dst_xmm = op0.reg & 15;
        const u8 imm = (kind == 0)
                           ? 0
                           : static_cast<u8>(instr.operands[2].imm);
        if ((kind == 1 || kind == 2) &&
            emit_sse_dot_product(instr, imm, /*dbl=*/kind == 2, next_rip)) {
            break;
        }
        u32 packed = kind | (static_cast<u32>(dst_xmm) << 2)
                     | (static_cast<u32>(imm) << 8);

        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(16, REG_JIT_CTX, JIT_CTX_OFF_MATERIALIZE >> 3));
        emit_helper_blr();

        if (is_memory_operand(op1.type)) {
            packed |= (1u << 16);
            // Bit 17 carries the guest encoding's VEX-ness across the helper
            // boundary. Without it the helper rebuilds a LEGACY-shaped
            // DecodedInstruction from a fixed opcode table, the interpreter
            // inside computes `aligned_form = true`, and a VEX form that
            // architecturally permits a misaligned operand raises #GP. Same
            // class of defect as the VPXOR fault that terminates a launcher, one layer
            // further out: there the bridge cleared prefixes.vex, here the
            // helper never had it.
            if (instr.prefixes.vex || m_current_original_vex)
                packed |= (1u << 17);
            emit_update_rip(instr_rip);
            emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
            emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
            emit(arm64::mov_x(2, REG_SCRATCH4));
        } else if (is_register_operand(op1.type)) {
            emit(arm64::mov_x(0, REG_CPU_STATE));
            emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
            emit_mov_imm32(2, op1.reg & 15);
        } else {
            return false;
        }
        emit_mov_imm32(3, packed);
        EMIT_SSE_MEM_HELPER_CALL(jit_sse41_op);
        emit_exit_if_pending_raise();
        break;
    }

    default: return std::nullopt;
    }

    return true;
}

} // namespace vitreo::cpu::jit
