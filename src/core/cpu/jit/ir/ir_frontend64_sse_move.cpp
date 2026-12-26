// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_sse_move.cpp
/// @brief Long-mode SSE moves and conversions that cross register files or
///        touch half a register, the byte shifts, and PTEST.
///
/// Semantics from the Intel SDM Vol. 2. Which bits of the destination a form
/// keeps and which it clears is the whole difference between most of them, so
/// each says so.

#include "ir_frontend64_rm.hpp"
#include "ir_frontend64_sse_common.hpp"
#include "core/math/host_fenv.hpp"

namespace vitreo::cpu::jit::ir {

namespace {

constexpr InsnVerdict kOk{true, DeclineReason::None};
constexpr InsnVerdict kRefused{false, DeclineReason::UnsupportedOperand};
constexpr InsnVerdict kBadPrefix{false, DeclineReason::UnsupportedPrefix};

/// MOVD/MOVQ between XMM and r/m, and MOVQ xmm, xmm/m64. Every write of an XMM
/// clears the bits above the value; a 32-bit GPR write clears bits 63:32.
FamilyVerdict try_movd_movq(IrBuilder& b, const DecodedInstruction& insn,
                            u64 next_rip) {
    bool to_gpr = false, wide = false;
    SsePfx prefix = SsePfx::None;
    switch (insn.opcode) {
    case Opcode::MOVD_XMM_RM32: break;
    case Opcode::MOVQ_XMM_RM64: wide = true; break;
    case Opcode::MOVD_RM32_XMM: to_gpr = true; break;
    case Opcode::MOVQ_RM64_XMM: to_gpr = true; wide = true; break;
    case Opcode::MOVQ_XMM_XMMM64: prefix = SsePfx::F3; wide = true; break;
    case Opcode::MOVQ_XMMM64_XMM: to_gpr = true; wide = true; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, prefix)) return kBadPrefix;
    if (insn.operand_count < 2) return kRefused;
    const auto& dst = insn.operands[0];
    const auto& src = insn.operands[1];
    if (is_xmm(dst) && is_xmm(src)) {
        if (dst.reg >= 16 || src.reg >= 16) return kRefused;
        b.xmm_write(static_cast<u8>(dst.reg),
                    b.vec_fn1(VecFn::LowQword, kElemD,
                              b.xmm_read(static_cast<u8>(src.reg))));
        return kOk;
    }
    const Type width = wide ? Type::I64 : Type::I32;
    if (!to_gpr) {
        if (!is_sse_reg(dst)) return kRefused;
        const ValueId n = read_rm(b, insn, src, width, next_rip);
        if (n == kInvalidValue) return kRefused;
        b.xmm_write(static_cast<u8>(dst.reg), wide ? b.v_zext64(n) : b.v_zext32(n));
        return kOk;
    }
    if (!is_sse_reg(src)) return kRefused;
    const u8 s = static_cast<u8>(src.reg);
    if (dst.type == (wide ? OperandType::Reg64 : OperandType::Reg32)) {
        const ValueId v = b.xmm_read(s);
        b.gpr_write(GuestReg{static_cast<u8>(dst.reg), width},
                    wide ? b.v_low64(v) : b.v_low32(v));
        return kOk;
    }
    if (dst.type != (wide ? OperandType::Mem64 : OperandType::Mem32)) return kRefused;
    const ValueId address = sse_address(b, insn, dst, next_rip);
    if (address == kInvalidValue) return kRefused;
    const ValueId v = b.xmm_read(s);
    b.store(width, address, wide ? b.v_low64(v) : b.v_low32(v), kMemFaultState);
    return kOk;
}

/// MOVLPS/MOVHPS (and the PD spellings) with m64, MOVHLPS, MOVLHPS, MOVDDUP,
/// MOVSLDUP, MOVSHDUP. The half a two-operand form does not name is kept.
FamilyVerdict try_half_moves(IrBuilder& b, const DecodedInstruction& insn,
                             u64 next_rip) {
    enum class Kind : u8 { LoadLow, LoadHigh, StoreLow, StoreHigh, Shuffle, Dup };
    Kind kind = Kind::Shuffle;
    SsePfx prefix = SsePfx::None;
    SseSrc source = SseSrc::M128;
    u16 lanes = 0;
    switch (insn.opcode) {
    case Opcode::MOVLPS_XMM_M64: case Opcode::MOVLPD_XMM_M64: kind = Kind::LoadLow; break;
    case Opcode::MOVHPS_XMM_M64: case Opcode::MOVHPD_XMM_M64: kind = Kind::LoadHigh; break;
    case Opcode::MOVLPS_M64_XMM: case Opcode::MOVLPD_M64_XMM: kind = Kind::StoreLow; break;
    case Opcode::MOVHPS_M64_XMM: case Opcode::MOVHPD_M64_XMM: kind = Kind::StoreHigh; break;
    case Opcode::MOVHLPS_XMM_XMM: lanes = sse_word_lanes(6, 7, 2, 3); break;
    case Opcode::MOVLHPS_XMM_XMM: lanes = sse_word_lanes(0, 1, 4, 5); break;
    case Opcode::MOVDDUP_XMM_XMMM64:
        kind = Kind::Dup; prefix = SsePfx::F2; source = SseSrc::M64; lanes = 0x44; break;
    case Opcode::MOVSLDUP_XMM_XMMM128:
        kind = Kind::Dup; prefix = SsePfx::F3; lanes = 0xA0; break;
    case Opcode::MOVSHDUP_XMM_XMMM128:
        kind = Kind::Dup; prefix = SsePfx::F3; lanes = 0xF5; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, prefix)) return kBadPrefix;
    if (insn.operand_count < 2) return kRefused;
    const auto& dst = insn.operands[0];
    const auto& src = insn.operands[1];
    if (kind == Kind::StoreLow || kind == Kind::StoreHigh) {
        if (dst.type != OperandType::Mem64 || !is_sse_reg(src)) return kRefused;
        const ValueId address = sse_address(b, insn, dst, next_rip);
        if (address == kInvalidValue) return kRefused;
        const ValueId v = b.xmm_read(static_cast<u8>(src.reg));
        b.store(Type::I64, address,
                kind == Kind::StoreLow
                    ? b.v_low64(v)
                    : b.vec_to_gpr(VecFn::ExtractLane, kElemD, Type::I64, v, 1),
                kMemFaultState);
        return kOk;
    }
    if (!is_sse_reg(dst)) return kRefused;
    const u8 d = static_cast<u8>(dst.reg);
    if (kind == Kind::LoadLow || kind == Kind::LoadHigh) {
        if (src.type != OperandType::Mem64) return kRefused;
        const ValueId n = read_rm(b, insn, src, Type::I64, next_rip);
        if (n == kInvalidValue) return kRefused;
        b.xmm_write(d, b.vec_from_gpr(VecFn::InsertLane, kElemD, b.xmm_read(d), n,
                                      kind == Kind::LoadHigh ? 1 : 0));
        return kOk;
    }
    if (kind == Kind::Shuffle && !is_sse_reg(src)) return kRefused;
    const ValueId v = sse_read_source(b, insn, src, source, next_rip);
    if (v == kInvalidValue) return kRefused;
    b.xmm_write(d, kind == Kind::Dup
                       ? b.vec_fn1(VecFn::PShufD, kElemS, v, lanes)
                       : b.vec_fn2(VecFn::Shuffle, kElemS, false, b.xmm_read(d), v,
                                   lanes));
    return kOk;
}

/// The 16-byte moves the copy family (try_long_mode_sse_copy) does not have:
/// the non-temporal stores and load, aligned like MOVAPS, and LDDQU, not.
FamilyVerdict try_vector_moves(IrBuilder& b, const DecodedInstruction& insn,
                               u64 next_rip) {
    bool store = false, aligned = true;
    switch (insn.opcode) {
    case Opcode::MOVNTPS_M128_XMM: case Opcode::MOVNTPD_M128_XMM:
    case Opcode::MOVNTDQ_M128_XMM: store = true; break;
    case Opcode::MOVNTDQA_XMM_M128: break;
    case Opcode::LDDQU_XMM_M128: aligned = false; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, aligned ? SsePfx::None : SsePfx::F2)) return kBadPrefix;
    if (insn.operand_count < 2) return kRefused;
    const auto& mem = insn.operands[store ? 0 : 1];
    const auto& reg = insn.operands[store ? 1 : 0];
    if (mem.type != OperandType::Mem128 || !is_sse_reg(reg)) return kRefused;
    const u8 r = static_cast<u8>(reg.reg);
    const ValueId address = sse_address(b, insn, mem, next_rip);
    if (address == kInvalidValue) return kRefused;
    if (store)
        b.store_nontemporal128(address, b.xmm_read(r), kMemFaultState);
    else
        b.xmm_write(r, aligned ? b.load_aligned128(address, kMemFaultState)
                               : b.load(Type::V128, address, kMemFaultState));
    return kOk;
}

/// CVT(T)SS2SI, CVT(T)SD2SI: a value outside the result's range, or a NaN, is
/// the integer indefinite with Invalid.
FamilyVerdict try_to_integer(IrBuilder& b, const DecodedInstruction& insn,
                             u64 next_rip) {
    bool truncate = false, dbl = false, wide = false;
    switch (insn.opcode) {
    case Opcode::CVTSS2SI_R32_XMMM32: break;
    case Opcode::CVTSS2SI_R64_XMMM32: wide = true; break;
    case Opcode::CVTTSS2SI_R32_XMMM32: truncate = true; break;
    case Opcode::CVTTSS2SI_R64_XMMM32: truncate = true; wide = true; break;
    case Opcode::CVTSD2SI_R32_XMMM64: dbl = true; break;
    case Opcode::CVTSD2SI_R64_XMMM64: dbl = true; wide = true; break;
    case Opcode::CVTTSD2SI_R32_XMMM64: truncate = true; dbl = true; break;
    case Opcode::CVTTSD2SI_R64_XMMM64: truncate = true; dbl = true; wide = true; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, dbl ? SsePfx::F2 : SsePfx::F3)) return kBadPrefix;
    if (!math::sse_alternate_nan_handling())
        return {false, DeclineReason::UnsupportedOpcode};
    if (insn.operand_count < 2 ||
        insn.operands[0].type != (wide ? OperandType::Reg64 : OperandType::Reg32))
        return kRefused;
    const ValueId v = sse_read_source(b, insn, insn.operands[1],
                                      dbl ? SseSrc::M64 : SseSrc::M32, next_rip);
    if (v == kInvalidValue) return kRefused;
    const Type width = wide ? Type::I64 : Type::I32;
    b.gpr_write(GuestReg{static_cast<u8>(insn.operands[0].reg), width},
                b.vec_to_gpr(truncate ? VecFn::CvttF2Int : VecFn::CvtF2Int,
                             dbl ? kElemD : kElemS, width, v));
    return kOk;
}

/// CVTSI2SS xmm, r/m: rounded by MXCSR.RC; bits 127:32 are kept.
FamilyVerdict try_from_integer(IrBuilder& b, const DecodedInstruction& insn,
                               u64 next_rip) {
    if (insn.opcode != Opcode::CVTSI2SS_XMM_RM32 &&
        insn.opcode != Opcode::CVTSI2SS_XMM_RM64) return std::nullopt;
    if (!sse_prefixes_ok(insn, SsePfx::F3)) return kBadPrefix;
    if (!math::sse_alternate_nan_handling())
        return {false, DeclineReason::UnsupportedOpcode};
    if (insn.operand_count < 2 || !is_sse_reg(insn.operands[0])) return kRefused;
    const u8 d = static_cast<u8>(insn.operands[0].reg);
    const ValueId n = read_rm(
        b, insn, insn.operands[1],
        insn.opcode == Opcode::CVTSI2SS_XMM_RM64 ? Type::I64 : Type::I32, next_rip);
    if (n == kInvalidValue) return kRefused;
    b.xmm_write(d, b.vec_from_gpr(VecFn::CvtInt2F, kElemS, b.xmm_read(d), n));
    return kOk;
}

/// PINSRB/W/D/Q and PEXTRB/W/D/Q: the lane is the immediate modulo the count.
FamilyVerdict try_lane_moves(IrBuilder& b, const DecodedInstruction& insn,
                             u64 next_rip) {
    bool insert = false;
    u8 elem = kElemH;
    switch (insn.opcode) {
    case Opcode::PINSRB_XMM_RM8_IMM8: insert = true; elem = kElemB; break;
    case Opcode::PINSRW_XMM_R32M16_IMM8: insert = true; break;
    case Opcode::PINSRD_XMM_RM32_IMM8: insert = true; elem = kElemS; break;
    case Opcode::PINSRQ_XMM_RM64_IMM8: insert = true; elem = kElemD; break;
    case Opcode::PEXTRB_RM8_XMM_IMM8: elem = kElemB; break;
    case Opcode::PEXTRW_R32_XMM_IMM8: break;
    case Opcode::PEXTRD_RM32_XMM_IMM8:
    case Opcode::EXTRACTPS_RM32_XMM_IMM8: elem = kElemS; break;
    case Opcode::PEXTRQ_RM64_XMM_IMM8: elem = kElemD; break;
    default: return std::nullopt;
    }
    if (!sse_prefixes_ok(insn, SsePfx::None)) return kBadPrefix;
    if (insn.operand_count < 3 || !is_immediate_operand(insn.operands[2].type))
        return kRefused;
    const u16 lane = static_cast<u16>(static_cast<u8>(insn.operands[2].imm) &
                                      ((16u >> elem) - 1u));
    const auto& reg = insn.operands[insert ? 0 : 1];
    const auto& rm = insn.operands[insert ? 1 : 0];
    if (!is_sse_reg(reg)) return kRefused;
    const u8 x = static_cast<u8>(reg.reg);
    const Type value = elem == kElemD ? Type::I64 : Type::I32;
    const Type memory = elem == kElemB ? Type::I8 : elem == kElemH ? Type::I16 : value;
    // A register r/m is 32 bits wide for the byte and word forms, and an
    // extract zero-extends into it.
    const bool gpr = rm.type == (elem == kElemD ? OperandType::Reg64 : OperandType::Reg32);
    ValueId address = kInvalidValue;
    if (!gpr) {
        const OperandType want = elem == kElemB ? OperandType::Mem8
                               : elem == kElemH ? OperandType::Mem16
                               : elem == kElemS ? OperandType::Mem32
                                                : OperandType::Mem64;
        if (rm.type != want) return kRefused;
        address = sse_address(b, insn, rm, next_rip);
        if (address == kInvalidValue) return kRefused;
    }
    const GuestReg g{static_cast<u8>(rm.reg), value};
    if (insert) {
        ValueId n = gpr ? b.gpr_read(g) : b.load(memory, address, kMemFaultState);
        if (!gpr && memory != value) n = b.zext(value, n);
        b.xmm_write(x, b.vec_from_gpr(VecFn::InsertLane, elem, b.xmm_read(x), n, lane));
        return kOk;
    }
    const ValueId n = b.vec_to_gpr(VecFn::ExtractLane, elem, value, b.xmm_read(x), lane);
    if (gpr) b.gpr_write(g, n);
    else b.store(memory, address, memory == value ? n : b.trunc(memory, n), kMemFaultState);
    return kOk;
}

/// PSLLDQ, PSRLDQ and PALIGNR: whole-register byte shifts. A count past the
/// end shifts in zeros only.
FamilyVerdict try_byte_shifts(IrBuilder& b, const DecodedInstruction& insn,
                              u64 next_rip) {
    const bool align = insn.opcode == Opcode::PALIGNR_XMM_XMMM128_IMM8;
    if (!align && insn.opcode != Opcode::PSLLDQ_XMM_IMM8 &&
        insn.opcode != Opcode::PSRLDQ_XMM_IMM8) return std::nullopt;
    if (!sse_prefixes_ok(insn, SsePfx::None)) return kBadPrefix;
    const u32 at = align ? 2 : 1;
    if (insn.operand_count <= at || !is_sse_reg(insn.operands[0]) ||
        !is_immediate_operand(insn.operands[at].type)) return kRefused;
    const u8 d = static_cast<u8>(insn.operands[0].reg);
    u32 count = static_cast<u8>(insn.operands[at].imm);
    VecFn fn = insn.opcode == Opcode::PSLLDQ_XMM_IMM8 ? VecFn::ShlBytes
                                                      : VecFn::ShrBytes;
    if (align) {
        // (dst:src) >> count bytes. The source is read even when none of it
        // survives: it can still fault.
        const ValueId src = sse_read_source(b, insn, insn.operands[1],
                                            SseSrc::M128, next_rip);
        if (src == kInvalidValue) return kRefused;
        if (count < 16) {
            b.xmm_write(d, b.vec_fn2(VecFn::ByteAlign, kElemB, false, b.xmm_read(d),
                                     src, static_cast<u16>(count)));
            return kOk;
        }
        count -= 16;
    }
    const ValueId v = b.xmm_read(d);
    if (count == 0) return kOk;
    b.xmm_write(d, count >= 16 ? b.vec_binary(Op::VXor, kElemB, v, v)
                               : b.vec_fn1(fn, kElemB, v, static_cast<u16>(count)));
    return kOk;
}

/// PTEST: ZF = (src & dst) == 0, CF = (src & ~dst) == 0; OF, SF, AF, PF clear.
FamilyVerdict try_ptest(IrBuilder& b, const DecodedInstruction& insn, u64 next_rip,
                        ValueId& live_flags) {
    if (insn.opcode != Opcode::PTEST_XMM_XMMM128) return std::nullopt;
    if (!sse_prefixes_ok(insn, SsePfx::None)) return kBadPrefix;
    if (insn.operand_count < 2 || !is_sse_reg(insn.operands[0])) return kRefused;
    const ValueId src =
        sse_read_source(b, insn, insn.operands[1], SseSrc::M128, next_rip);
    if (src == kInvalidValue) return kRefused;
    live_flags = b.def_flags_vector(
        VecFn::PTest, kElemB, b.xmm_read(static_cast<u8>(insn.operands[0].reg)), src);
    return kOk;
}

}  // namespace

FamilyVerdict try_long_mode_sse_move(IrBuilder& builder,
                                     const DecodedInstruction& insn, u64 next_rip,
                                     ValueId& live_flags) {
    if (auto v = try_movd_movq(builder, insn, next_rip)) return v;
    if (auto v = try_half_moves(builder, insn, next_rip)) return v;
    if (auto v = try_vector_moves(builder, insn, next_rip)) return v;
    if (auto v = try_to_integer(builder, insn, next_rip)) return v;
    if (auto v = try_from_integer(builder, insn, next_rip)) return v;
    if (auto v = try_lane_moves(builder, insn, next_rip)) return v;
    if (auto v = try_byte_shifts(builder, insn, next_rip)) return v;
    return try_ptest(builder, insn, next_rip, live_flags);
}

}  // namespace vitreo::cpu::jit::ir
