// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_sse_fp.cpp
/// @brief Long-mode SSE floating point, compares, conversions between vectors,
///        shuffles and MOVSS.
///
/// Semantics from the Intel SDM Vol. 2, cited where they are easy to get
/// wrong. Every form is a row of one of two tables -- what the second operand
/// is, and which vector function combines it with the destination.
///
/// A memory source is loaded before the destination XMM is read: no vector
/// value may be live across an access that can fault, and a faulting
/// instruction must not have committed anything.
///
/// FP arithmetic needs the host's FPCR.AH: without it (pre-FEAT_AFP Macs) NaN
/// selection and MIN/MAX are not x86's, the forms decline, and the stencil
/// tier keeps its repair arms.

#include "ir_frontend64_sse_common.hpp"
#include "core/math/host_fenv.hpp"

namespace vitreo::cpu::jit::ir {

namespace {

constexpr u8 kB = kElemB, kH = kElemH, kS = kElemS, kD = kElemD;
using Src = SseSrc;
using Pfx = SsePfx;

/// xmm1 := fn(xmm1, xmm2/m), or fn(xmm2/m) for a one-operand function.
struct Form {
    VecFn fn{VecFn::None};
    u8 elem{kB};
    Src src{Src::M128};
    Pfx prefix{Pfx::None};
    bool fp{false};        ///< an FP operation: needs FPCR.AH
    bool one_operand{false};
    bool imm{false};       ///< vec_imm comes from the instruction's imm8
};

constexpr Form packed_fp(VecFn fn, u8 elem) { return {fn, elem, Src::M128, Pfx::None, true}; }
constexpr Form scalar_ss(VecFn fn) { return {fn, kS, Src::M32, Pfx::F3, true}; }
constexpr Form scalar_sd(VecFn fn) { return {fn, kD, Src::M64, Pfx::F2, true}; }
constexpr Form unary_fp(VecFn fn, u8 elem) {
    return {fn, elem, Src::M128, Pfx::None, true, true};
}

Form fp_form(Opcode op) noexcept {
    switch (op) {
    case Opcode::ADDPS_XMM_XMMM128: return packed_fp(VecFn::FAdd, kS);
    case Opcode::SUBPS_XMM_XMMM128: return packed_fp(VecFn::FSub, kS);
    case Opcode::MULPS_XMM_XMMM128: return packed_fp(VecFn::FMul, kS);
    case Opcode::DIVPS_XMM_XMMM128: return packed_fp(VecFn::FDiv, kS);
    case Opcode::MINPS_XMM_XMMM128: return packed_fp(VecFn::FMin, kS);
    case Opcode::MAXPS_XMM_XMMM128: return packed_fp(VecFn::FMax, kS);
    case Opcode::ADDPD_XMM_XMMM128: return packed_fp(VecFn::FAdd, kD);
    case Opcode::SUBPD_XMM_XMMM128: return packed_fp(VecFn::FSub, kD);
    case Opcode::MULPD_XMM_XMMM128: return packed_fp(VecFn::FMul, kD);
    case Opcode::DIVPD_XMM_XMMM128: return packed_fp(VecFn::FDiv, kD);
    case Opcode::MINPD_XMM_XMMM128: return packed_fp(VecFn::FMin, kD);
    case Opcode::MAXPD_XMM_XMMM128: return packed_fp(VecFn::FMax, kD);

    case Opcode::ADDSS_XMM_XMMM32: return scalar_ss(VecFn::FAdd);
    case Opcode::SUBSS_XMM_XMMM32: return scalar_ss(VecFn::FSub);
    case Opcode::MULSS_XMM_XMMM32: return scalar_ss(VecFn::FMul);
    case Opcode::DIVSS_XMM_XMMM32: return scalar_ss(VecFn::FDiv);
    case Opcode::MINSS_XMM_XMMM32: return scalar_ss(VecFn::FMin);
    case Opcode::MAXSS_XMM_XMMM32: return scalar_ss(VecFn::FMax);
    case Opcode::SQRTSS_XMM_XMMM32:  return scalar_ss(VecFn::FSqrtLane);
    case Opcode::RCPSS_XMM_XMMM32:   return scalar_ss(VecFn::FRecipLane);
    case Opcode::RSQRTSS_XMM_XMMM32: return scalar_ss(VecFn::FRsqrtLane);
    // ADDSD/SUBSD/MULSD predate this table (try_long_mode_sse_scalar_sd).
    case Opcode::DIVSD_XMM_XMMM64: return scalar_sd(VecFn::FDiv);
    case Opcode::MINSD_XMM_XMMM64: return scalar_sd(VecFn::FMin);
    case Opcode::MAXSD_XMM_XMMM64: return scalar_sd(VecFn::FMax);
    case Opcode::SQRTSD_XMM_XMMM64: return scalar_sd(VecFn::FSqrtLane);

    case Opcode::SQRTPS_XMM_XMMM128:  return unary_fp(VecFn::FSqrt, kS);
    case Opcode::SQRTPD_XMM_XMMM128:  return unary_fp(VecFn::FSqrt, kD);
    case Opcode::RCPPS_XMM_XMMM128:   return unary_fp(VecFn::FRecip, kS);
    case Opcode::RSQRTPS_XMM_XMMM128: return unary_fp(VecFn::FRsqrt, kS);

    // Conversions. Two source elements make two results, so CVTPS2PD and
    // CVTDQ2PD read an m64, which has no alignment rule (SDM: Type 5), and
    // CVTPD2PS and CVT(T)PD2DQ clear bits 127:64.
    case Opcode::CVTDQ2PS_XMM_XMMM128: return unary_fp(VecFn::CvtDq2Ps, kS);
    case Opcode::CVTPS2DQ_XMM_XMMM128: return unary_fp(VecFn::CvtF2Dq, kS);
    case Opcode::CVTTPS2DQ_XMM_XMMM128:
        return {VecFn::CvttF2Dq, kS, Src::M128, Pfx::F3, true, true};
    case Opcode::CVTPD2DQ_XMM_XMMM128:
        return {VecFn::CvtF2Dq, kD, Src::M128, Pfx::F2, true, true};
    case Opcode::CVTTPD2DQ_XMM_XMMM128: return unary_fp(VecFn::CvttF2Dq, kD);
    case Opcode::CVTPD2PS_XMM_XMMM128:  return unary_fp(VecFn::CvtPd2Ps, kD);
    case Opcode::CVTPS2PD_XMM_XMMM64:
        return {VecFn::CvtPs2Pd, kS, Src::M64, Pfx::None, true, true};
    case Opcode::CVTDQ2PD_XMM_XMMM64:
        return {VecFn::CvtDq2Pd, kS, Src::M64, Pfx::F3, true, true};
    case Opcode::CVTSS2SD_XMM_XMMM32: return scalar_ss(VecFn::FCvtLane);
    case Opcode::CVTSD2SS_XMM_XMMM64: return scalar_sd(VecFn::FCvtLane);

    // HADDPS: F2 0F 7C; HADDPD: 66 0F 7C. The destination's pairs are the
    // low half of the result.
    case Opcode::HADDPS_XMM_XMMM128:
        return {VecFn::FHAdd, kS, Src::M128, Pfx::F2, true};
    case Opcode::HADDPD_XMM_XMMM128:
        return {VecFn::FHAdd, kD, Src::M128, Pfx::None, true};

    // The predicate is imm8[2:0] (SDM CMPPS, legacy forms).
    case Opcode::CMPPS_XMM_XMMM128_IMM8:
        return {VecFn::FCmp, kS, Src::M128, Pfx::None, true, false, true};
    case Opcode::CMPPD_XMM_XMMM128_IMM8:
        return {VecFn::FCmp, kD, Src::M128, Pfx::None, true, false, true};
    case Opcode::CMPSS_XMM_XMMM32_IMM8:
        return {VecFn::FCmp, kS, Src::M32, Pfx::F3, true, false, true};
    case Opcode::CMPSD_XMM_XMMM64_IMM8:
        return {VecFn::FCmp, kD, Src::M64, Pfx::F2, true, false, true};

    case Opcode::ANDNPS_XMM_XMMM128: case Opcode::ANDNPD_XMM_XMMM128:
    case Opcode::PANDN_XMM_XMMM128:
        return {VecFn::AndNot, kB};
    case Opcode::PSHUFD_XMM_XMMM128_IMM8:
        return {VecFn::PShufD, kS, Src::M128, Pfx::None, false, true, true};
    case Opcode::PSHUFLW_XMM_XMMM128_IMM8:
        return {VecFn::PShufLW, kH, Src::M128, Pfx::F2, false, true, true};
    case Opcode::PSHUFHW_XMM_XMMM128_IMM8:
        return {VecFn::PShufHW, kH, Src::M128, Pfx::F3, false, true, true};
    case Opcode::PSHUFB_XMM_XMMM128:
        return {VecFn::PShufB, kB};
    // By operand 2's low qword, which is not reduced modulo the element size.
    case Opcode::PSLLW_XMM_XMMM128: return {VecFn::ShlV, kH};
    case Opcode::PSLLD_XMM_XMMM128: return {VecFn::ShlV, kS};
    case Opcode::PSLLQ_XMM_XMMM128: return {VecFn::ShlV, kD};
    case Opcode::PSRLW_XMM_XMMM128: return {VecFn::ShrV, kH};
    case Opcode::PSRLD_XMM_XMMM128: return {VecFn::ShrV, kS};
    case Opcode::PSRLQ_XMM_XMMM128: return {VecFn::ShrV, kD};
    case Opcode::PSRAW_XMM_XMMM128: return {VecFn::SarV, kH};
    case Opcode::PSRAD_XMM_XMMM128: return {VecFn::SarV, kS};
    case Opcode::SHUFPS_XMM_XMMM128_IMM8:
    case Opcode::SHUFPD_XMM_XMMM128_IMM8:
        return {VecFn::Shuffle, kS, Src::M128, Pfx::None, false, false, true};
    default: return {};
    }
}

u16 form_immediate(Opcode op, VecFn fn, u8 imm) noexcept {
    if (fn == VecFn::FCmp) return imm & 7u;
    if (op == Opcode::SHUFPS_XMM_XMMM128_IMM8)
        return sse_word_lanes(imm & 3u, (imm >> 2) & 3u, 4u + ((imm >> 4) & 3u),
                          4u + ((imm >> 6) & 3u));
    if (op == Opcode::SHUFPD_XMM_XMMM128_IMM8) {
        const u32 lo = (imm & 1u) * 2u, hi = 4u + ((imm >> 1) & 1u) * 2u;
        return sse_word_lanes(lo, lo + 1, hi, hi + 1);
    }
    return imm;
}

FamilyVerdict try_sse_form(IrBuilder& b, const DecodedInstruction& insn,
                           u64 next_rip) {
    const Form form = fp_form(insn.opcode);
    if (form.fn == VecFn::None) return std::nullopt;
    if (!sse_prefixes_ok(insn, form.prefix))
        return {false, DeclineReason::UnsupportedPrefix};
    if (form.fp && !math::sse_alternate_nan_handling())
        return {false, DeclineReason::UnsupportedOpcode};
    const InsnVerdict refused{false, DeclineReason::UnsupportedOperand};
    if (insn.operand_count < (form.imm ? 3 : 2)) return refused;
    const auto& dst = insn.operands[0];
    if (!is_xmm(dst) || dst.reg >= 16) return refused;
    const u8 d = static_cast<u8>(dst.reg);
    u16 imm = 0;
    if (form.imm) {
        if (!is_immediate_operand(insn.operands[2].type)) return refused;
        imm = form_immediate(insn.opcode, form.fn,
                             static_cast<u8>(insn.operands[2].imm));
    }
    const ValueId src = sse_read_source(b, insn, insn.operands[1], form.src, next_rip);
    if (src == kInvalidValue) return refused;
    b.xmm_write(d, form.one_operand
                       ? b.vec_fn1(form.fn, form.elem, src, imm)
                       : b.vec_fn2(form.fn, form.elem, form.src != Src::M128,
                                   b.xmm_read(d), src, imm));
    return {true, DeclineReason::None};
}

/// UNPCKLPS/HPS/LPD/HPD: the destination's elements come first, as in ZIP.
FamilyVerdict try_sse_unpack(IrBuilder& b, const DecodedInstruction& insn,
                             u64 next_rip) {
    Op op = Op::VZipLo;
    u8 elem = kS;
    switch (insn.opcode) {
    case Opcode::UNPCKLPS_XMM_XMMM128: break;
    case Opcode::UNPCKHPS_XMM_XMMM128: op = Op::VZipHi; break;
    case Opcode::UNPCKLPD_XMM_XMMM128: elem = kD; break;
    case Opcode::UNPCKHPD_XMM_XMMM128: op = Op::VZipHi; elem = kD; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, Pfx::None))
        return {false, DeclineReason::UnsupportedPrefix};
    const InsnVerdict refused{false, DeclineReason::UnsupportedOperand};
    if (insn.operand_count < 2) return refused;
    const auto& dst = insn.operands[0];
    if (!is_xmm(dst) || dst.reg >= 16) return refused;
    const u8 d = static_cast<u8>(dst.reg);
    const ValueId src = sse_read_source(b, insn, insn.operands[1], Src::M128, next_rip);
    if (src == kInvalidValue) return refused;
    b.xmm_write(d, b.vec_binary(op, elem, b.xmm_read(d), src));
    return {true, DeclineReason::None};
}

/// COMISS/UCOMISS/COMISD/UCOMISD: ZF,PF,CF from the unordered compare, OF, SF
/// and AF cleared. COMIS* signals Invalid for a QNaN, UCOMIS* only for an SNaN.
FamilyVerdict try_sse_compare_flags(IrBuilder& b, const DecodedInstruction& insn,
                                    u64 next_rip, ValueId& live_flags) {
    VecFn fn = VecFn::FComi;
    bool dbl = false;
    switch (insn.opcode) {
    case Opcode::COMISS_XMM_XMMM32: break;
    case Opcode::UCOMISS_XMM_XMMM32: fn = VecFn::FUcomi; break;
    case Opcode::COMISD_XMM_XMMM64: dbl = true; break;
    case Opcode::UCOMISD_XMM_XMMM64: fn = VecFn::FUcomi; dbl = true; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, Pfx::None))
        return {false, DeclineReason::UnsupportedPrefix};
    if (!math::sse_alternate_nan_handling())
        return {false, DeclineReason::UnsupportedOpcode};
    const InsnVerdict refused{false, DeclineReason::UnsupportedOperand};
    if (insn.operand_count < 2) return refused;
    const auto& lhs = insn.operands[0];
    if (!is_xmm(lhs) || lhs.reg >= 16) return refused;
    const ValueId src = sse_read_source(b, insn, insn.operands[1],
                                    dbl ? Src::M64 : Src::M32, next_rip);
    if (src == kInvalidValue) return refused;
    live_flags = b.def_flags_vector(fn, dbl ? kD : kS,
                                    b.xmm_read(static_cast<u8>(lhs.reg)), src);
    return {true, DeclineReason::None};
}

/// MOVSS. The register form keeps the destination's bits 127:32, the load
/// clears them, the store writes four bytes (SDM MOVSS).
FamilyVerdict try_sse_movss(IrBuilder& b, const DecodedInstruction& insn,
                            u64 next_rip) {
    if (insn.opcode != Opcode::MOVSS_XMM_XMMM32 &&
        insn.opcode != Opcode::MOVSS_XMMM32_XMM) return std::nullopt;
    if (!sse_prefixes_ok(insn, Pfx::F3))
        return {false, DeclineReason::UnsupportedPrefix};
    const InsnVerdict refused{false, DeclineReason::UnsupportedOperand};
    if (insn.operand_count < 2) return refused;
    const auto& dst = insn.operands[0];
    const auto& src = insn.operands[1];
    if (is_xmm(dst) && is_xmm(src)) {
        if (dst.reg >= 16 || src.reg >= 16) return refused;
        const u8 d = static_cast<u8>(dst.reg);
        const ValueId from = b.xmm_read(static_cast<u8>(src.reg));
        b.xmm_write(d, b.vec_fn2(VecFn::Shuffle, kS, false, b.xmm_read(d), from,
                                 sse_word_lanes(4, 1, 2, 3)));
        return {true, DeclineReason::None};
    }
    if (is_xmm(dst)) {
        if (dst.reg >= 16) return refused;
        const ValueId v = sse_read_source(b, insn, src, Src::M32, next_rip);
        if (v == kInvalidValue) return refused;
        b.xmm_write(static_cast<u8>(dst.reg), v);
        return {true, DeclineReason::None};
    }
    if (dst.type != OperandType::Mem32 || !is_xmm(src) || src.reg >= 16)
        return refused;
    const ValueId address =
        build_long_mode_ea(b, dst.mem, next_rip, insn.prefixes.address_size);
    if (address == kInvalidValue) return refused;
    b.store(Type::I32, address,
            b.v_low32(b.xmm_read(static_cast<u8>(src.reg))), kMemFaultState);
    return {true, DeclineReason::None};
}

/// MOVMSKPS/MOVMSKPD/PMOVMSKB r32, xmm: the elements' sign bits, zero-extended.
FamilyVerdict try_sse_movemask(IrBuilder& b, const DecodedInstruction& insn) {
    u8 elem = kS;
    switch (insn.opcode) {
    case Opcode::MOVMSKPS_R32_XMM: break;
    case Opcode::MOVMSKPD_R32_XMM: elem = kD; break;
    case Opcode::PMOVMSKB_R32_XMM: elem = kB; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, Pfx::None))
        return {false, DeclineReason::UnsupportedPrefix};
    const auto& dst = insn.operands[0];
    const auto& src = insn.operands[1];
    if (insn.operand_count < 2 || dst.type != OperandType::Reg32 ||
        !is_xmm(src) || src.reg >= 16)
        return {false, DeclineReason::UnsupportedOperand};
    b.gpr_write(GuestReg{static_cast<u8>(dst.reg), Type::I32},
                b.vec_to_gpr(VecFn::MoveMask, elem, Type::I32,
                             b.xmm_read(static_cast<u8>(src.reg))));
    return {true, DeclineReason::None};
}

/// VFMADD / VFMSUB / VFNMADD / VFNMSUB, scalar, all three operand orders: one
/// rounding, DEST[127:32 or 127:64] kept, DEST[255:128] cleared (Intel SDM
/// Vol. 2C, "VFMADD132SD/VFMADD213SD/VFMADD231SD").
FamilyVerdict try_fma_scalar(IrBuilder& b, const DecodedInstruction& insn,
                             u64 next_rip) {
    enum class Order : u8 { F132, F213, F231 };
    Order order{};
    bool dbl = false;
    u16 sign = 0;
#define VITREO_FMA_ORDERS(name, sign_bits)                                          \
    case Opcode::name##132SS_XMM_XMM_XMMM32: order = Order::F132; sign = sign_bits; break; \
    case Opcode::name##213SS_XMM_XMM_XMMM32: order = Order::F213; sign = sign_bits; break; \
    case Opcode::name##231SS_XMM_XMM_XMMM32: order = Order::F231; sign = sign_bits; break; \
    case Opcode::name##132SD_XMM_XMM_XMMM64:                                        \
        order = Order::F132; sign = sign_bits; dbl = true; break;                   \
    case Opcode::name##213SD_XMM_XMM_XMMM64:                                        \
        order = Order::F213; sign = sign_bits; dbl = true; break;                   \
    case Opcode::name##231SD_XMM_XMM_XMMM64:                                        \
        order = Order::F231; sign = sign_bits; dbl = true; break;
    switch (insn.opcode) {
    VITREO_FMA_ORDERS(VFMADD, 0)
    VITREO_FMA_ORDERS(VFMSUB, kFmaNegateAddend)
    VITREO_FMA_ORDERS(VFNMADD, kFmaNegateProduct)
    VITREO_FMA_ORDERS(VFNMSUB, kFmaNegateProduct | kFmaNegateAddend)
    default: return std::nullopt;
    }
#undef VITREO_FMA_ORDERS
    const auto& px = insn.prefixes;
    if (!px.vex || px.vex_l || px.evex || px.lock || px.rep || px.repne)
        return {false, DeclineReason::UnsupportedPrefix};
    if (!math::sse_alternate_nan_handling() || insn.operand_count < 2 ||
        !is_sse_reg(insn.operands[0]) || px.vex_vvvv >= 16)
        return {false, DeclineReason::UnsupportedOperand};
    // The decoder types a VEX memory operand by the vector length; the opcode
    // says how much of it is read.
    X86Operand src = insn.operands[1];
    if (is_memory_operand(src.type))
        src.type = dbl ? OperandType::Mem64 : OperandType::Mem32;
    const ValueId rm = sse_read_source(b, insn, src, dbl ? Src::M64 : Src::M32,
                                       next_rip);
    if (rm == kInvalidValue) return {false, DeclineReason::UnsupportedOperand};
    const u8 dst = static_cast<u8>(insn.operands[0].reg);
    const ValueId d = b.xmm_read(dst);
    const ValueId v = b.xmm_read(px.vex_vvvv);
    const u8 elem = dbl ? kD : kS;
    // The low bits of the selector name the operand that is the destination.
    const ValueId r =
        order == Order::F132 ? b.vec_fma_lane(elem, d, rm, v, sign | 0)
      : order == Order::F213 ? b.vec_fma_lane(elem, v, d, rm, sign | 1)
                             : b.vec_fma_lane(elem, v, rm, d, sign | 2);
    b.xmm_write(dst, r);
    b.ymm_clear_high(dst);
    return {true, DeclineReason::None};
}

}  // namespace

FamilyVerdict try_long_mode_sse_fp(IrBuilder& builder,
                                   const DecodedInstruction& insn, u64 next_rip,
                                   ValueId& live_flags) {
    if (auto v = try_sse_form(builder, insn, next_rip)) return v;
    if (auto v = try_sse_movss(builder, insn, next_rip)) return v;
    if (auto v = try_sse_compare_flags(builder, insn, next_rip, live_flags)) return v;
    if (auto v = try_sse_unpack(builder, insn, next_rip)) return v;
    if (auto v = try_sse_movemask(builder, insn)) return v;
    if (auto v = try_fma_scalar(builder, insn, next_rip)) return v;
    return try_long_mode_sse_move(builder, insn, next_rip, live_flags);
}

}  // namespace vitreo::cpu::jit::ir
