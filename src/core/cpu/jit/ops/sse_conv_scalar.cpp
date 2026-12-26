// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo JIT -- scalar conversions: CVTSI2SS/SD, CVT(T)SS2SI and
// CVT(T)SD2SI in r32 and r64 forms, CVTSS2SD and CVTSD2SS.
//
// One family of compile_sse's legacy SSE opcode space, split out of
// ops/sse.cpp (ADR-0006 step 3) as pure code motion: the case arms are
// verbatim. compile_sse (ops/sse.cpp) owns the dispatch chain and the
// shared end-of-instruction tail; see the declaration in jit_compiler.hpp
// for the nullopt / false / true contract.

#include "sse_internal.hpp"

namespace vitreo::cpu::jit {

// The host's own conversions raise MXCSR's flags in FPSR (Invalid, Inexact),
// harvested into MXCSR like those of the arithmetic, and round by FPCR.RMode,
// which the block's SSE environment probe installs from MXCSR.RC.
// Results and flags: tests/oracle_data/sse_convert_flags_probe.expected.

// The V register whose low lane is a scalar xmm/m32|m64 source: its XMM cache
// register, or V0.
std::optional<u8> JitCompiler::emit_sse_scalar_source(
    const DecodedInstruction& instr, const Operand& op, bool dbl, u64 next_rip) {
    if (is_register_operand(op.type)) {
        const u8 xmm = static_cast<u8>(op.reg & 15);
        if (xmm_cache_fits(xmm)) return xmm_cache_source(xmm);
        const u32 off = xmm_u64_off(xmm, 0);
        if (!(dbl ? fits_ldr_x_offset(off) : fits_ldr_w_offset(off))) return std::nullopt;
        emit(dbl ? arm64::ldr_d_uoff(0, REG_CPU_STATE, off >> 3)
                 : arm64::ldr_s_uoff(0, REG_CPU_STATE, off >> 2));
        return u8{0};
    }
    emit_compute_ea(REG_SCRATCH4, op.mem, next_rip);
    emit_m128_align_check_if_required(REG_SCRATCH4, instr, op);
    if (dbl) {
        emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
        emit(arm64::fmov_d_from_x(0, REG_SCRATCH0));
    } else {
        emit_guest_load32(REG_SCRATCH0, REG_SCRATCH4);
        emit(arm64::fmov_s_from_w(0, REG_SCRATCH0));
    }
    return u8{0};
}

// The V register a scalar result for XMM @p dst is computed into: the
// destination's cache register when the host operation keeps the elements x86
// keeps (FPCR.NEP), else V1.
u8 JitCompiler::emit_sse_scalar_dest(u8 dst) {
    if (!math::sse_scalar_merges_in_place()) return u8{1};
    if (xmm_cache_fits(dst) && !m_vregs_clobbered) return xmm_cache_source(dst);
    // The operation reads what it writes: give it nothing to wait for.
    emit(arm64::movi_v16b(1, 0));
    return u8{1};
}

// XMM @p dst's low lane := V<v>'s; the rest of the register is kept.
bool JitCompiler::emit_sse_scalar_merge(u8 dst, u8 v, bool dbl) {
    if (v >= kXmmCacheBase) {  // emit_sse_scalar_dest's: merged already
        emit_xmm_wt_store(dst);
        xmm_cache_publish(dst);
        m_xmm_cache_aware = true;
        return true;
    }
    if (xmm_cache_fits(dst) && !m_vregs_clobbered) {
        const u8 vd = xmm_cache_source(dst);
        emit(arm64::ins_v_elem(vd, 0, v, 0, dbl ? arm64::VS_D : arm64::VS_S));
        emit_xmm_wt_store(dst);
        xmm_cache_publish(dst);
        m_xmm_cache_aware = true;
        return true;
    }
    const u32 off = xmm_u64_off(dst, 0);
    if (!(dbl ? fits_ldr_x_offset(off) : fits_ldr_w_offset(off))) return false;
    emit(dbl ? arm64::str_d_uoff(v, REG_CPU_STATE, off >> 3)
             : arm64::str_s_uoff(v, REG_CPU_STATE, off >> 2));
    return true;
}

// Intel SDM Vol. 2 CVTSI2SS xmm, r/m32: i32 → f32 lane 0; upper 96 kept.
bool JitCompiler::compile_sse_conv_cvtsi2ss_rm32(
    const DecodedInstruction& instr, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    if (is_register_operand(op1.type)) {
        emit_load_gpr32(REG_SCRATCH0, op1.reg);
    } else {
        emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
        emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
        emit_guest_load32(REG_SCRATCH0, REG_SCRATCH4);
    }
    const u8 v = emit_sse_scalar_dest(op0.reg & 15);
    emit(arm64::scvtf_s_gpr(v, REG_SCRATCH0, /*x=*/false));
    return emit_sse_scalar_merge(op0.reg & 15, v, /*dbl=*/false);
}

// Intel SDM Vol. 2 CVTSI2SD xmm, r/m32: i32 → f64 low qword; high kept.
bool JitCompiler::compile_sse_conv_cvtsi2sd_rm32(
    const DecodedInstruction& instr, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    if (is_register_operand(op1.type)) {
        emit_load_gpr32(REG_SCRATCH0, op1.reg);
    } else {
        emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
        emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
        emit_guest_load32(REG_SCRATCH0, REG_SCRATCH4);
    }
    const u8 v = emit_sse_scalar_dest(op0.reg & 15);
    emit(arm64::scvtf_d_from_w(v, REG_SCRATCH0));
    return emit_sse_scalar_merge(op0.reg & 15, v, /*dbl=*/true);
}

// Intel SDM Vol. 2 CVT(T)SS2SI / CVT(T)SD2SI, r32 and r64. FRINT32/FRINT64
// already give the integer indefinite's value for a NaN and for a result out
// of the destination's range, so the FCVTZS after it is exact.
bool JitCompiler::compile_sse_conv_fp2si(
    const DecodedInstruction& instr, u64 next_rip, bool dbl, bool wide,
    bool truncate) {
    const auto source = emit_sse_scalar_source(instr, instr.operands[1], dbl, next_rip);
    if (!source) return false;
    const arm64::FSize fs = dbl ? arm64::FS_D : arm64::FS_S;
    emit(arm64::mov_v16b(1, *source));  // see sse_scalar_merges_in_place
    emit(arm64::frint_range_scalar(1, 1, fs, wide, truncate));
    emit(arm64::fcvtzs_gpr(REG_SCRATCH0, 1, fs, wide));
    if (wide) emit_store_gpr64(REG_SCRATCH0, instr.operands[0].reg);
    else emit_store_gpr32(REG_SCRATCH0, instr.operands[0].reg);
    return true;
}

// Intel SDM Vol. 2 CVTSS2SD: f32 → f64 in low qword; high qword kept.
bool JitCompiler::compile_sse_conv_cvtss2sd(
    const DecodedInstruction& instr, u64 next_rip) {
    const auto source = emit_sse_scalar_source(instr, instr.operands[1], false, next_rip);
    if (!source) return false;
    const u8 v = emit_sse_scalar_dest(instr.operands[0].reg & 15);
    emit(arm64::fcvt_d_from_s(v, *source));
    return emit_sse_scalar_merge(instr.operands[0].reg & 15, v, /*dbl=*/true);
}

// Intel SDM Vol. 2 CVTSD2SS: f64 → f32 lane 0; upper 96 bits kept.
bool JitCompiler::compile_sse_conv_cvtsd2ss(
    const DecodedInstruction& instr, u64 next_rip) {
    const auto source = emit_sse_scalar_source(instr, instr.operands[1], true, next_rip);
    if (!source) return false;
    const u8 v = emit_sse_scalar_dest(instr.operands[0].reg & 15);
    emit(arm64::fcvt_s_from_d(v, *source));
    return emit_sse_scalar_merge(instr.operands[0].reg & 15, v, /*dbl=*/false);
}

std::optional<bool> JitCompiler::compile_sse_conv_scalar(
    const DecodedInstruction& instr, u64 instr_rip, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    (void)op0; (void)op1; (void)instr_rip;

    switch (instr.opcode) {

    case Opcode::CVTSI2SS_XMM_RM32:
        return compile_sse_conv_cvtsi2ss_rm32(instr, next_rip);

    case Opcode::CVTSI2SD_XMM_RM32:
        return compile_sse_conv_cvtsi2sd_rm32(instr, next_rip);

    case Opcode::CVTSS2SI_R32_XMMM32:
    case Opcode::CVTTSS2SI_R32_XMMM32:
        return compile_sse_conv_fp2si(instr, next_rip, /*dbl=*/false, /*wide=*/false,
            instr.opcode == Opcode::CVTTSS2SI_R32_XMMM32);

    case Opcode::CVTSD2SI_R32_XMMM64:
    case Opcode::CVTTSD2SI_R32_XMMM64:
        return compile_sse_conv_fp2si(instr, next_rip, /*dbl=*/true, /*wide=*/false,
            instr.opcode == Opcode::CVTTSD2SI_R32_XMMM64);

    case Opcode::CVTSS2SI_R64_XMMM32:
    case Opcode::CVTTSS2SI_R64_XMMM32:
        return compile_sse_conv_fp2si(instr, next_rip, /*dbl=*/false, /*wide=*/true,
            instr.opcode == Opcode::CVTTSS2SI_R64_XMMM32);

    case Opcode::CVTSD2SI_R64_XMMM64:
    case Opcode::CVTTSD2SI_R64_XMMM64:
        return compile_sse_conv_fp2si(instr, next_rip, /*dbl=*/true, /*wide=*/true,
            instr.opcode == Opcode::CVTTSD2SI_R64_XMMM64);

    case Opcode::CVTSS2SD_XMM_XMMM32:
        return compile_sse_conv_cvtss2sd(instr, next_rip);

    case Opcode::CVTSD2SS_XMM_XMMM64:
        return compile_sse_conv_cvtsd2ss(instr, next_rip);

    default: return std::nullopt;
    }

    return true;
}

} // namespace vitreo::cpu::jit
