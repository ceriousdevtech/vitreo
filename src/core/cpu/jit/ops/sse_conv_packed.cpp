// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo JIT -- packed XMM conversions: CVTPS2PD, CVTDQ2PS, CVTPS2DQ/
// CVTTPS2DQ, CVTDQ2PD, CVTPD2PS and CVTPD2DQ/CVTTPD2DQ.
//
// One family of compile_sse's legacy SSE opcode space, split out of
// ops/sse.cpp (ADR-0006 step 3) as pure code motion: the case arms are
// verbatim. compile_sse (ops/sse.cpp) owns the dispatch chain and the
// shared end-of-instruction tail; see the declaration in jit_compiler.hpp
// for the nullopt / false / true contract.

#include "sse_internal.hpp"

namespace vitreo::cpu::jit {

// ---- CVTPS2PD xmm, xmm/m64 ----
bool JitCompiler::compile_sse_cvtps2pd(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    u8 dst_xmm = op0.reg & 15;
    // Native: FCVTL Vd.2D, Vn.2S widens the low two singles to two
    // doubles, which is the whole instruction (Intel SDM Vol. 2
    // CVTPS2PD). Widening float to double is exact, so the only exception
    // either architecture raises is invalid on a signalling NaN, and both
    // do that identically. Previously a jit_sse_op call.
    //
    // VCVTPS2PD xmm1, xmm2/m64 zeroes DEST[MAXVL-1:128]; VCVTPS2PD ymm1,
    // xmm2/m128 widens all four singles (FCVTL2 for SRC[127:64]). Neither
    // VEX form has an alignment requirement.
    if (instr.prefixes.vex) {
        if (m_vec_lane_split) return false;
        const bool wide = instr.prefixes.vex_l;
        const u32 off_d = xmm_u64_off(dst_xmm, 0);
        const u32 off_dhi = ymm_high_u64_off(dst_xmm, 0);
        if (!fits_ldr_q_offset(off_d) || !fits_ldr_q_offset(off_dhi)) {
            return false;
        }
        if (is_register_operand(op1.type)) {
            const u32 off_s = xmm_u64_off(op1.reg & 15, 0);
            if (!fits_ldr_q_offset(off_s)) return false;
            emit(arm64::ldr_q_uoff(1, REG_CPU_STATE, off_s >> 4));
        } else if (wide) {
            emit_load_m128_operand(1, instr, op1, next_rip);
        } else {
            emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
            emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
            emit(arm64::fmov_d_from_x(1, REG_SCRATCH0));
        }
        emit(arm64::fcvtl_2d_2s(0, 1));
        if (wide) {
            emit(arm64::fcvtl2_2d_4s(2, 1));
        } else {
            emit(arm64::movi_v16b(2, 0));
        }
        emit(arm64::str_q_uoff(0, REG_CPU_STATE, off_d >> 4));
        emit(arm64::str_q_uoff(2, REG_CPU_STATE, off_dhi >> 4));
        return true;
    }
    {
        const u32 off_d = vec_off(dst_xmm);
        if (fits_ldr_q_offset(off_d)) {
            if (is_register_operand(op1.type)) {
                const u32 off_s = vec_off(op1.reg & 15);
                if (fits_ldr_q_offset(off_s) &&
                    xmm_cache_fits(dst_xmm, op1.reg & 15)) {
                    // XMM register cache: FCVTL reads its whole source
                    // before writing, so the destination may alias it.
                    const u8 vs = xmm_cache_source(op1.reg & 15);
                    const u8 vd = static_cast<u8>(kXmmCacheBase + dst_xmm);
                    emit(arm64::fcvtl_2d_2s(vd, vs));
                    emit_xmm_wt_store(dst_xmm);  // == STR Q vd -> off_d
                    xmm_cache_publish(dst_xmm);
                    m_xmm_cache_aware = true;
                    return true;
                }
                if (fits_ldr_q_offset(off_s)) {
                    emit(arm64::ldr_q_uoff(1, REG_CPU_STATE, off_s >> 4));
                    emit(arm64::fcvtl_2d_2s(0, 1));
                    emit(arm64::str_q_uoff(0, REG_CPU_STATE, off_d >> 4));
                    return true;
                }
            } else {
                emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
                emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
                emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
                emit(arm64::ins_v_gpr(1, 0, REG_SCRATCH0, arm64::VS_D));
                emit(arm64::fcvtl_2d_2s(0, 1));
                emit(arm64::str_q_uoff(0, REG_CPU_STATE, off_d >> 4));
                return true;
            }
        }
    }
    if (is_register_operand(op1.type)) {
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
        emit(arm64::movz_w(2, 3));
        emit(arm64::movz_w(3, dst_xmm));
        emit(arm64::movz_w(4, op1.reg & 15));
        EMIT_SSE_OP_CALL();
    } else {
        emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
        emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
        emit(arm64::movz_w(2, 4));
        emit(arm64::movz_w(3, dst_xmm));
        emit(arm64::mov_x(4, REG_SCRATCH4));
        EMIT_SSE_OP_MEM_CALL();
    }
    return true;
}

// Intel SDM Vol. 2 CVTDQ2PS: 4×i32 → 4×f32 (SCVTF.4S).
bool JitCompiler::compile_sse_cvtdq2ps(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    const u8 dst_xmm = op0.reg & 15;
    const u32 off_d = vec_off(dst_xmm);
    if (!fits_ldr_q_offset(off_d)) return false;
    // SCVTF rounds by FPCR.RMode and raises Inexact, which is MXCSR.PE.
    if (const auto vs = xmm_cache_rm_source(instr, op1, dst_xmm, dst_xmm, next_rip)) {
        emit(arm64::scvtf_v4s(static_cast<u8>(kXmmCacheBase + dst_xmm), *vs));
        emit_xmm_wt_store(dst_xmm);
        xmm_cache_publish(dst_xmm);
        m_xmm_cache_aware = true;
        return true;
    }
    if (is_register_operand(op1.type)) {
        const u32 off_s = vec_off(op1.reg & 15);
        if (!fits_ldr_q_offset(off_s)) return false;
        emit(arm64::ldr_q_uoff(1, REG_CPU_STATE, off_s >> 4));
    } else {
        // EA parked in X21 before the first load: emit_guest_load64 / the
        // x64 region load clobbers X4 and may BLR, so the second qword's
        // address must not live there. Same shape as EMIT_SSE_NEON_RR's
        // memory arm. This arm used to `return false` in long mode, so
        // every `cvtdq2ps xmm, [mem]` in an x64 guest was interpreted:
        // 24,463,665 delegated instructions in a browser renderer.
        emit_load_m128_operand(1, instr, op1, next_rip);
    }
    emit(arm64::scvtf_v4s(0, 1));
    emit(arm64::str_q_uoff(0, REG_CPU_STATE, off_d >> 4));
    return true;
}

// Intel SDM Vol. 2 CVTPS2DQ / CVTTPS2DQ: 4×f32 → 4×i32 with indefinite
// 0x80000000 and MXCSR.IE on overflow/NaN: FRINT32Z/X (frint_range_v) give
// exactly that value and flag, and the FCVTZS after them is exact.
bool JitCompiler::compile_sse_cvtps2dq(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    const u8 dst_xmm = op0.reg & 15;
    const u32 off_d = vec_off(dst_xmm);
    if (!fits_ldr_q_offset(off_d)) return false;
    const bool truncate = (instr.opcode == Opcode::CVTTPS2DQ_XMM_XMMM128);
    if (const auto vs = xmm_cache_rm_source(instr, op1, dst_xmm, dst_xmm, next_rip)) {
        const u8 vd = static_cast<u8>(kXmmCacheBase + dst_xmm);
        emit(arm64::frint_range_v(vd, *vs, arm64::FS_S, false, truncate));
        emit(arm64::fcvtzs_v(vd, vd, arm64::FS_S));
        emit_xmm_wt_store(dst_xmm);
        xmm_cache_publish(dst_xmm);
        m_xmm_cache_aware = true;
        return true;
    }
    if (is_register_operand(op1.type)) {
        const u32 off_s = vec_off(op1.reg & 15);
        if (!fits_ldr_q_offset(off_s)) return false;
        emit(arm64::ldr_q_uoff(3, REG_CPU_STATE, off_s >> 4));
    } else {
        // See CVTDQ2PS above: EA parked in X21, and no longer declined in
        // long mode.
        emit_load_m128_operand(3, instr, op1, next_rip);
    }
    emit(arm64::frint_range_v(2, 3, arm64::FS_S, false, truncate));
    emit(arm64::fcvtzs_v(2, 2, arm64::FS_S));
    emit(arm64::str_q_uoff(2, REG_CPU_STATE, off_d >> 4));
    return true;
}

// Intel SDM Vol. 2 CVTDQ2PD: two packed i32 (low 64) → two f64.
bool JitCompiler::compile_sse_cvtdq2pd(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    const u8 dst_xmm = op0.reg & 15;
    // VCVTDQ2PD xmm1, xmm2/m64 (VEX.128) zeroes DEST[MAXVL-1:128];
    // VCVTDQ2PD ymm1, xmm2/m128 (VEX.256) converts all four dwords
    // (Intel SDM Vol. 2 CVTDQ2PD). vvvv is reserved (sse_vex_lowered_
    // directly admits only 1111b). int32 -> double is exact, so there is
    // no rounding and no MXCSR effect; no alignment requirement.
    if (instr.prefixes.vex) {
        if (m_vec_lane_split) return false;
        const bool wide = instr.prefixes.vex_l;
        const u32 off_d = xmm_u64_off(dst_xmm, 0);
        const u32 off_dhi = ymm_high_u64_off(dst_xmm, 0);
        if (!fits_ldr_q_offset(off_d) || !fits_ldr_q_offset(off_dhi)) {
            return false;
        }
        // Every source dword is in a GPR before any destination write: the
        // destination may be the source register.
        if (is_register_operand(op1.type)) {
            const u32 off_s = xmm_u64_off(op1.reg & 15, 0);
            if (!fits_ldr_x_offset(off_s) || !fits_ldr_x_offset(off_s + 8)) {
                return false;
            }
            emit(arm64::ldr_x_uoff(REG_SCRATCH0, REG_CPU_STATE, off_s >> 3));
            if (wide) {
                emit(arm64::ldr_x_uoff(REG_SCRATCH1, REG_CPU_STATE,
                                       (off_s + 8) >> 3));
            }
        } else if (wide) {
            emit_compute_ea(REG_CALL_TMP, op1.mem, next_rip);
            emit_guest_load64(REG_SCRATCH0, REG_CALL_TMP);
            emit(arm64::add_x_imm(REG_SCRATCH4, REG_CALL_TMP, 8));
            emit(arm64::mov_x(REG_CALL_TMP, REG_SCRATCH0));
            emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
            emit(arm64::mov_x(REG_SCRATCH1, REG_SCRATCH0));
            emit(arm64::mov_x(REG_SCRATCH0, REG_CALL_TMP));
        } else {
            emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
            emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
        }
        emit(arm64::lsr_x_imm(REG_SCRATCH2, REG_SCRATCH0, 32));
        emit(arm64::scvtf_d_from_w(0, REG_SCRATCH0));
        emit(arm64::scvtf_d_from_w(1, REG_SCRATCH2));
        emit(arm64::ins_v_elem(0, 1, 1, 0, arm64::VS_D));
        if (wide) {
            emit(arm64::lsr_x_imm(REG_SCRATCH2, REG_SCRATCH1, 32));
            emit(arm64::scvtf_d_from_w(2, REG_SCRATCH1));
            emit(arm64::scvtf_d_from_w(3, REG_SCRATCH2));
            emit(arm64::ins_v_elem(2, 1, 3, 0, arm64::VS_D));
        } else {
            emit(arm64::movi_v16b(2, 0));
        }
        emit(arm64::str_q_uoff(0, REG_CPU_STATE, off_d >> 4));
        emit(arm64::str_q_uoff(2, REG_CPU_STATE, off_dhi >> 4));
        return true;
    }
    const u32 off_lo = xmm_u64_off(dst_xmm, 0);
    const u32 off_hi = xmm_u64_off(dst_xmm, 1);
    if (!fits_ldr_x_offset(off_lo) || !fits_ldr_x_offset(off_hi)) {
        return false;
    }
    if (is_register_operand(op1.type)) {
        const u32 src_off = xmm_u64_off(op1.reg & 15, 0);
        if (!fits_ldr_x_offset(src_off)) {
            return false;
        }
        emit(arm64::ldr_x_uoff(REG_SCRATCH0, REG_CPU_STATE, src_off >> 3));
    } else {
        emit_compute_ea(REG_SCRATCH4, op1.mem, next_rip);
        emit_m128_align_check_if_required(REG_SCRATCH4, instr, op1);
        emit_guest_load64(REG_SCRATCH0, REG_SCRATCH4);
    }
    emit(arm64::lsr_x_imm(REG_SCRATCH1, REG_SCRATCH0, 32));
    emit(arm64::scvtf_d_from_w(0, REG_SCRATCH0));
    emit(arm64::scvtf_d_from_w(1, REG_SCRATCH1));
    emit(arm64::fmov_x_from_d(REG_SCRATCH0, 0));
    emit(arm64::fmov_x_from_d(REG_SCRATCH1, 1));
    emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE, off_lo >> 3));
    emit(arm64::str_x_uoff(REG_SCRATCH1, REG_CPU_STATE, off_hi >> 3));
    return true;
}

// Intel SDM Vol. 2 CVTPD2PS: two f64 → two f32 in low 64; high 64 zero.
// VCVTPD2PS xmm1, ymm2/m256 (VEX.256) converts FOUR doubles into the
// whole of xmm1 and zeroes YMM1[255:128]. It is a 256->128 narrowing, not
// two independent 128-bit lanes, so it cannot use the lane split; the
// VEX bridge hands it here directly with vex/vex_l still set.
bool JitCompiler::compile_sse_cvtpd2ps(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    if (m_vec_lane_split) return false;
    const bool wide = instr.prefixes.vex && instr.prefixes.vex_l;
    if (instr.prefixes.vex && !wide) return false;  // VEX.128: bridge
    const u8 dst_xmm = op0.reg & 15;
    const u32 off_lo = xmm_u64_off(dst_xmm, 0);
    const u32 dhi = ymm_high_u64_off(dst_xmm, 0);
    const u32 scr = jit_vec_scratch_off();
    const bool src_is_reg = is_register_operand(op1.type);
    // Where the source doubles are read from as Q registers: the
    // register's XMM and YMM-high slots, or (m256) the staging scratch.
    const u32 src_lo = src_is_reg ? xmm_u64_off(op1.reg & 15, 0) : scr;
    const u32 src_hi =
        src_is_reg ? ymm_high_u64_off(op1.reg & 15, 0) : scr + 16;
    if (!fits_ldr_q_offset(off_lo)) return false;
    if (wide && (!fits_ldr_x_offset(dhi) || !fits_ldr_x_offset(dhi + 8) ||
                 !fits_ldr_q_offset(src_lo) || !fits_ldr_q_offset(src_hi) ||
                 (!src_is_reg && !fits_ldr_x_offset(scr + 24)))) {
        return false;
    }
    if (src_is_reg && !fits_ldr_q_offset(src_lo)) return false;
    // Every lane at once (ARM ARM FCVTN/FCVTN2), narrowed under FPCR, which
    // carries MXCSR.RC/FTZ/DAZ. IE, OE, UE and PE come from the host's sticky
    // accumulator. FCVTN zeroes V1[127:64], so one STR Q writes the whole
    // legacy destination. Only the memory loads write NZCV.
    const bool hold = !src_is_reg && must_hold_nzcv_over_load();
    if (hold) emit_nzcv_spill();
    if (src_is_reg) {
        emit(arm64::ldr_q_uoff(0, REG_CPU_STATE, src_lo >> 4));
        if (wide) emit(arm64::ldr_q_uoff(5, REG_CPU_STATE, src_hi >> 4));
    } else if (wide) {
        // m256, no alignment requirement (VEX). Stage all four qwords
        // memory-to-CpuState before any destination byte is written,
        // so a fault anywhere in the operand leaves DEST untouched, and
        // because a non-linear load's helper clobbers V0-V7. EA parked in
        // X21; each piece's address is an ADD X from it.
        emit_compute_ea(REG_CALL_TMP, op1.mem, next_rip);
        for (u32 piece = 0; piece < 4; ++piece) {
            u8 addr = REG_CALL_TMP;
            if (piece != 0) {
                emit(arm64::add_x_imm(REG_SCRATCH4, REG_CALL_TMP,
                                      piece * 8));
                addr = REG_SCRATCH4;
            }
            emit_guest_load64(REG_SCRATCH0, addr);
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                                   (scr + piece * 8) >> 3));
        }
        emit(arm64::ldr_q_uoff(0, REG_CPU_STATE, src_lo >> 4));
        emit(arm64::ldr_q_uoff(5, REG_CPU_STATE, src_hi >> 4));
    } else {
        // Legacy m128 (Intel SDM Vol. 2 CVTPD2PS: 16-byte aligned). One
        // guarded 16-byte load: an aligned operand cannot cross a page,
        // and the 128-bit access checks addr and addr+15, so a fault
        // still leaves DEST unwritten. Two separately guarded 8-byte
        // loads were the whole extra cost of this form. V0 is the
        // narrowing source; the cold stub never holds it across a
        // helper (emit_guest_load128).
        emit_compute_ea(REG_CALL_TMP, op1.mem, next_rip);
        const bool aligned =
            emit_m128_align_check_if_required(REG_CALL_TMP, instr, op1);
        if (m_block_is_64bit) {
            emit_guest_load_m128(0, REG_CALL_TMP, aligned);
        } else if (m_cfg.linear_jit && m_memory.is_linear()) {
            emit(arm64::mov_w(9, REG_CALL_TMP));
            const u8 base = m_linear_base_pinned ? REG_LINEAR_BASE
                                                : REG_SCRATCH3;
            if (!m_linear_base_pinned) {
                emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_JIT_CTX,
                                       JIT_CTX_OFF_LINEAR_BASE >> 3));
            }
            emit(arm64::add_x_uxtw(REG_SCRATCH3, base, 9));
            emit(arm64::ldr_q_uoff(0, REG_SCRATCH3, 0));
            emit_vector_tso_fence();
        } else {
            emit_guest_load64(REG_SCRATCH0, REG_CALL_TMP);
            emit(arm64::add_x_imm(REG_SCRATCH4, REG_CALL_TMP, 8));
            emit(arm64::mov_x(REG_CALL_TMP, REG_SCRATCH0));
            emit_guest_load64(REG_SCRATCH1, REG_SCRATCH4);
            emit(arm64::fmov_d_from_x(0, REG_CALL_TMP));
            emit(arm64::ins_v_gpr(0, 1, REG_SCRATCH1, arm64::VS_D));
        }
    }
    emit(arm64::fcvtn_2s_2d(1, 0));
    if (wide) emit(arm64::fcvtn2_4s_2d(1, 5));
    emit(arm64::str_q_uoff(1, REG_CPU_STATE, off_lo >> 4));
    if (wide) {
        emit(arm64::str_x_uoff(31, REG_CPU_STATE, dhi >> 3));
        emit(arm64::str_x_uoff(31, REG_CPU_STATE, (dhi + 8) >> 3));
    }
    if (hold) emit_nzcv_fill();
    return true;
}

// Intel SDM Vol. 2 CVTPD2DQ / CVTTPD2DQ: two f64 → two i32 in DEST[63:0],
// DEST[127:64] := 0; VCVT(T)PD2DQ xmm1, ymm2/m256 converts four doubles
// into all of xmm1. Every VEX form zeroes DEST[MAXVL-1:128] and has no
// alignment requirement; the legacy m128 must be 16-byte aligned.
// Indefinite 0x80000000 and MXCSR.IE on overflow/NaN.
bool JitCompiler::compile_sse_cvtpd2dq(const DecodedInstruction& instr,
                                       u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    if (m_vec_lane_split) return false;
    const bool vex = instr.prefixes.vex;
    const u32 lanes = (vex && instr.prefixes.vex_l) ? 4u : 2u;
    const u8 dst_xmm = op0.reg & 15;
    const u32 off_lo = xmm_u64_off(dst_xmm, 0);
    const u32 off_dhi = ymm_high_u64_off(dst_xmm, 0);
    const u32 scr = jit_vec_scratch_off();
    if (!fits_ldr_q_offset(off_lo) || (vex && !fits_ldr_q_offset(off_dhi))) {
        return false;
    }
    // Where each source double is read from: the register's XMM and
    // YMM-high qwords, or the staging scratch for a memory operand.
    u32 src_off[4] = {};
    const bool src_is_reg = is_register_operand(op1.type);
    for (u32 i = 0; i < lanes; ++i) {
        src_off[i] = !src_is_reg ? scr + i * 8u
                   : i < 2 ? xmm_u64_off(op1.reg & 15, static_cast<u8>(i))
                           : ymm_high_u64_off(op1.reg & 15,
                                              static_cast<u8>(i - 2));
        if (!fits_ldr_x_offset(src_off[i])) return false;
    }
    if (!src_is_reg) {
        // Stage the whole operand before any destination byte is
        // written, so a fault anywhere in it leaves DEST untouched. EA
        // parked in X21: in long mode the region probe clobbers X4.
        if (lanes == 2) {
            emit_load_m128_operand(0, instr, op1, next_rip);
            emit(arm64::str_q_uoff(0, REG_CPU_STATE, scr >> 4));
        } else {
            emit_compute_ea(REG_CALL_TMP, op1.mem, next_rip);
        }
        for (u32 piece = 0; lanes == 4 && piece < lanes; ++piece) {
            u8 addr = REG_CALL_TMP;
            if (piece != 0) {
                emit(arm64::add_x_imm(REG_SCRATCH4, REG_CALL_TMP, piece * 8));
                addr = REG_SCRATCH4;
            }
            emit_guest_load64(REG_SCRATCH0, addr);
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                                   (scr + piece * 8) >> 3));
        }
    }
    const bool truncate = (instr.opcode == Opcode::CVTTPD2DQ_XMM_XMMM128);
    // XTN zeroes V2[127:64], the legacy form's DEST[127:64].
    for (u32 i = 0; i < lanes; i += 2) {
        const u8 v = static_cast<u8>(i + 2);
        emit(arm64::ldr_d_uoff(0, REG_CPU_STATE, src_off[i] >> 3));
        emit(arm64::ldr_d_uoff(1, REG_CPU_STATE, src_off[i + 1] >> 3));
        emit(arm64::ins_v_elem(0, 1, 1, 0, arm64::VS_D));
        emit(arm64::frint_range_v(0, 0, arm64::FS_D, false, truncate));
        emit(arm64::fcvtzs_v(0, 0, arm64::FS_D));
        emit(arm64::xtn_2s_2d(v, 0));
        if (i != 0) emit(arm64::ins_v_elem(2, 1, v, 0, arm64::VS_D));
    }
    emit(arm64::str_q_uoff(2, REG_CPU_STATE, off_lo >> 4));
    if (vex) {
        emit(arm64::movi_v16b(3, 0));
        emit(arm64::str_q_uoff(3, REG_CPU_STATE, off_dhi >> 4));
    }
    return true;
}

std::optional<bool> JitCompiler::compile_sse_conv_packed(
    const DecodedInstruction& instr, u64 instr_rip, u64 next_rip) {
    const auto& op0 = instr.operands[0];
    const auto& op1 = instr.operands[1];
    (void)op0; (void)op1; (void)instr_rip;

    switch (instr.opcode) {

    case Opcode::CVTPS2PD_XMM_XMMM64:
        return compile_sse_cvtps2pd(instr, next_rip);
    case Opcode::CVTDQ2PS_XMM_XMMM128:
        return compile_sse_cvtdq2ps(instr, next_rip);
    case Opcode::CVTPS2DQ_XMM_XMMM128:
    case Opcode::CVTTPS2DQ_XMM_XMMM128:
        return compile_sse_cvtps2dq(instr, next_rip);
    case Opcode::CVTDQ2PD_XMM_XMMM64:
        return compile_sse_cvtdq2pd(instr, next_rip);
    case Opcode::CVTPD2PS_XMM_XMMM128:
        return compile_sse_cvtpd2ps(instr, next_rip);
    case Opcode::CVTPD2DQ_XMM_XMMM128:
    case Opcode::CVTTPD2DQ_XMM_XMMM128:
        return compile_sse_cvtpd2dq(instr, next_rip);

    default: return std::nullopt;
    }

    return true;
}

} // namespace vitreo::cpu::jit
