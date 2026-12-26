// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_mul_div.cpp
/// @brief Long-mode DIV/IDIV and MUL/IMUL at the narrow widths, and the
///        two- and three-operand IMUL forms
///
/// Split out of ir_frontend.cpp by pure code motion; each function is one
/// self-contained section of `build_long_mode_insn`, which calls them in
/// their original order (ir_frontend64.cpp).

#include "ir_frontend64_rm.hpp"

namespace vitreo::cpu::jit::ir {

FamilyVerdict try_long_mode_divide(
    IrBuilder& builder, const DecodedInstruction& insn, u64 next_rip) {
    InsnVerdict verdict{false, DeclineReason::UnsupportedOpcode};
    const auto& px = insn.prefixes;
    // DIV / IDIV at every width.
    //
    // One op with a helper lowering, not arithmetic the frontend assembles.
    // A zero divisor, or a quotient that does not fit the destination, raises
    // #DE and must commit NOTHING -- a conditional fault with a conditional
    // commit, which the IR has no in-instruction control flow to express any
    // other way. `Op::Divide` makes the decision and the two register writes
    // indivisible, and the emitted code branches on its status.
    //
    // Flags are UNDEFINED after both (Intel SDM Vol. 2 DIV/IDIV), so no record
    // is published and any pending one survives -- which is what the reference
    // does too.
    struct DivForm { ir::DivideKind kind; Type width; };
    DivForm divf{ir::DivideKind::Div8, Type::Void};
    switch (insn.opcode) {
    case Opcode::DIV_RM8:   divf = {ir::DivideKind::Div8,   Type::I8};  break;
    case Opcode::IDIV_RM8:  divf = {ir::DivideKind::Idiv8,  Type::I8};  break;
    case Opcode::DIV_RM16:  divf = {ir::DivideKind::Div16,  Type::I16}; break;
    case Opcode::IDIV_RM16: divf = {ir::DivideKind::Idiv16, Type::I16}; break;
    case Opcode::DIV_RM32:  divf = {ir::DivideKind::Div32,  Type::I32}; break;
    case Opcode::IDIV_RM32: divf = {ir::DivideKind::Idiv32, Type::I32}; break;
    case Opcode::DIV_RM64:  divf = {ir::DivideKind::Div64,  Type::I64}; break;
    case Opcode::IDIV_RM64: divf = {ir::DivideKind::Idiv64, Type::I64}; break;
    default: break;
    }
    if (divf.width != Type::Void && !px.lock && !px.rep && !px.repne &&
        !px.vex && !px.evex && insn.operand_count >= 1) {
        verdict.reason = DeclineReason::UnsupportedOperand;
        const auto& src = insn.operands[0];
        const Type w = divf.width;
        const OperandType reg_type = w == Type::I8  ? OperandType::Reg8
                                   : w == Type::I16 ? OperandType::Reg16
                                   : w == Type::I32 ? OperandType::Reg32
                                                    : OperandType::Reg64;
        const OperandType mem_type = w == Type::I8  ? OperandType::Mem8
                                   : w == Type::I16 ? OperandType::Mem16
                                   : w == Type::I32 ? OperandType::Mem32
                                                    : OperandType::Mem64;
        ValueId divisor = kInvalidValue;
        if (src.type == reg_type && src.reg < 16) {
            divisor = builder.gpr_read(GuestReg{narrow_reg_index(insn, src), w});
        } else if (src.type == mem_type) {
            const ValueId address =
                build_long_mode_ea(builder, src.mem, next_rip, px.address_size);
            if (address != kInvalidValue)
                divisor = builder.load(w, address, kMemFaultState);
        }
        if (divisor != kInvalidValue) {
            builder.divide(divisor, static_cast<u8>(divf.kind), kMemFaultState);
            return {true, DeclineReason::None};
        }
        return verdict;
    }
    return std::nullopt;
}

/// MUL/IMUL r/m32 and r/m64: EDX:EAX or RDX:RAX := accumulator * operand.
FamilyVerdict try_long_mode_mul_wide(
    IrBuilder& builder, const DecodedInstruction& insn, u64 next_rip,
    ValueId& live_flags) {
    const auto& px = insn.prefixes;
    bool sign = false;
    Type w = Type::Void;
    switch (insn.opcode) {
    case Opcode::MUL_RM32:  w = Type::I32; break;
    case Opcode::MUL_RM64:  w = Type::I64; break;
    case Opcode::IMUL_RM32: sign = true; w = Type::I32; break;
    case Opcode::IMUL_RM64: sign = true; w = Type::I64; break;
    default: return std::nullopt;
    }
    if (px.lock || px.rep || px.repne || px.vex || px.evex || insn.operand_count < 1)
        return std::nullopt;
    const ValueId factor = read_rm(builder, insn, insn.operands[0], w, next_rip);
    if (factor == kInvalidValue)
        return InsnVerdict{false, DeclineReason::UnsupportedOperand};
    const ValueId accumulator = builder.gpr_read(GuestReg{0, w});
    // The records take the halves as the stencil tier publishes them; each
    // decides CF = OF = "the high half is more than an extension of the low"
    // for itself (Intel SDM Vol. 2 MUL, IMUL).
    if (w == Type::I64) {
        const ValueId low = builder.binary(Op::Mul, w, accumulator, factor);
        const ValueId high = sign ? builder.smulh(accumulator, factor)
                                  : builder.umulh(accumulator, factor);
        live_flags = builder.def_flags(
            flag_record(sign ? FlagOp::Imul64 : FlagOp::Mul64), high, low);
        builder.gpr_write(GuestReg{0, w}, low);
        builder.gpr_write(GuestReg{2, w}, high);
        return InsnVerdict{true, DeclineReason::None};
    }
    const auto widen = [&](ValueId v) {
        return sign ? builder.sext(Type::I64, v) : builder.zext(Type::I64, v);
    };
    const ValueId product =
        builder.binary(Op::Mul, Type::I64, widen(accumulator), widen(factor));
    const ValueId low = builder.trunc(w, product);
    const ValueId high = builder.trunc(w, builder.shift_imm(Op::Shr, Type::I64, product, 32));
    live_flags = sign ? builder.def_flags(flag_record(FlagOp::Imul32), product, product)
                      : builder.def_flags(flag_record(FlagOp::Mul32), low, high);
    builder.gpr_write(GuestReg{0, w}, low);
    builder.gpr_write(GuestReg{2, w}, high);
    return InsnVerdict{true, DeclineReason::None};
}

FamilyVerdict try_long_mode_mul_accumulator(
    IrBuilder& builder, const DecodedInstruction& insn, u64 next_rip,
    ValueId& live_flags) {
    InsnVerdict verdict{false, DeclineReason::UnsupportedOpcode};
    const auto& px = insn.prefixes;
    // MUL / IMUL, one-operand: the forms that write the IMPLICIT accumulator
    // pair. At 8 bits the whole product lands in AX; at 16 it is split DX:AX.
    // The SDM defines CF and OF only -- "the high half is not just an
    // extension of the low one" -- and leaves SF, ZF, AF and PF undefined.
    // Intel processors give those one repeatable value (SF and PF of the low
    // half, ZF = AF = 0; scalar_insn_checksum_probe --all-flags), so a
    // multiply is a FULL flag writer and publishes a record: `Mul8`/`Mul16`
    // or `Imul8`/`Imul16`, each of which reads the whole product.
    //
    // The 8- and 16-bit widths; `try_long_mode_mul_wide` has the others.
    struct WideMul { bool sign; Type width; };
    WideMul acc{false, Type::Void};
    switch (insn.opcode) {
    case Opcode::MUL_RM8:   acc = {false, Type::I8};  break;
    case Opcode::MUL_RM16:  acc = {false, Type::I16}; break;
    case Opcode::IMUL_RM8:  acc = {true,  Type::I8};  break;
    case Opcode::IMUL_RM16: acc = {true,  Type::I16}; break;
    default: break;
    }
    if (acc.width != Type::Void && !px.lock && !px.rep && !px.repne &&
        !px.vex && !px.evex && insn.operand_count >= 1) {
        verdict.reason = DeclineReason::UnsupportedOperand;
        const auto& src = insn.operands[0];
        const Type w = acc.width;
        const u32 bits = static_cast<u32>(type_bits(w));
        const OperandType reg_type = w == Type::I8 ? OperandType::Reg8
                                                   : OperandType::Reg16;
        const OperandType mem_type = w == Type::I8 ? OperandType::Mem8
                                                   : OperandType::Mem16;
        const bool from_memory = src.type == mem_type;
        if ((src.type == reg_type && src.reg < 16) || from_memory) {
            ValueId factor = kInvalidValue;
            if (from_memory) {
                const ValueId address =
                    build_long_mode_ea(builder, src.mem, next_rip, px.address_size);
                if (address != kInvalidValue)
                    factor = builder.load(w, address, kMemFaultState);
            } else {
                factor = builder.gpr_read(GuestReg{narrow_reg_index(insn, src), w});
            }
            if (factor != kInvalidValue) {
                const auto widen = [&](ValueId v) {
                    return acc.sign ? builder.sext(Type::I64, v)
                                    : builder.zext(Type::I64, v);
                };
                // AL for the byte form, AX for the word form.
                const ValueId accumulator = builder.gpr_read(GuestReg{0, w});
                const ValueId product = builder.binary(Op::Mul, Type::I64,
                    widen(accumulator), widen(factor));
                const ValueId high =
                    builder.shift_imm(Op::Shr, Type::I64, product,
                                      static_cast<u8>(bits));
                if (w == Type::I8) {
                    // The byte form's whole product is AX; there is no DX half.
                    builder.gpr_write(GuestReg{0, Type::I16},
                                      builder.trunc(Type::I16, product));
                } else {
                    builder.gpr_write(GuestReg{0, Type::I16},
                                      builder.trunc(Type::I16, product));
                    builder.gpr_write(GuestReg{2, Type::I16},
                                      builder.trunc(Type::I16, high));
                }
                // The record reads the whole product (signed for IMUL) from
                // flag_src and decides the overflow question itself.
                const FlagState::FlagOp record = acc.sign
                    ? (w == Type::I8 ? FlagState::FlagOp::Imul8
                                     : FlagState::FlagOp::Imul16)
                    : (w == Type::I8 ? FlagState::FlagOp::Mul8
                                     : FlagState::FlagOp::Mul16);
                const FlagDef def{FlagRepr::InCpuStateRecord, NzcvKind::None,
                                  record, 0, false, false};
                live_flags = builder.def_flags(def, product, product);
                return {true, DeclineReason::None};
            }
        }
        return verdict;
    }
    return std::nullopt;
}

FamilyVerdict try_long_mode_imul(
    IrBuilder& builder, const DecodedInstruction& insn, u64 next_rip,
    ValueId& live_flags) {
    InsnVerdict verdict{false, DeclineReason::UnsupportedOpcode};
    const auto& px = insn.prefixes;
    // IMUL, two- and three-operand forms. Not the one-operand form: that one
    // writes the implicit DX:AX pair, which is a different instruction wearing
    // the same mnemonic.
    //
    // The SDM defines CF and OF -- both set when the product does not fit the
    // destination -- and leaves ZF/SF/PF/AF undefined (Intel SDM Vol. 2
    // IMUL). Intel processors give those one repeatable value (SF and PF of
    // the result, ZF = AF = 0; scalar_insn_checksum_probe --all-flags), so
    // these are FULL flag writers and publish the `Imul16`/`Imul32`/`Imul64`
    // records, as the stencil compiler does.
    //
    // Below 64 bits the record reads the full product, which fits an I64
    // multiply of sign-extended halves; at 64 it reads the high half
    // (`SMulH`) and the low half.
    struct MulForm { Type width; bool from_imm; };
    MulForm mulf{Type::Void, false};
    switch (insn.opcode) {
    case Opcode::IMUL_R16_RM16: mulf = {Type::I16, false}; break;
    case Opcode::IMUL_R32_RM32: mulf = {Type::I32, false}; break;
    case Opcode::IMUL_R64_RM64: mulf = {Type::I64, false}; break;
    case Opcode::IMUL_R16_RM16_IMM8:
    case Opcode::IMUL_R16_RM16_IMM16: mulf = {Type::I16, true}; break;
    case Opcode::IMUL_R32_RM32_IMM8:
    case Opcode::IMUL_R32_RM32_IMM32: mulf = {Type::I32, true}; break;
    case Opcode::IMUL_R64_RM64_IMM8:
    case Opcode::IMUL_R64_RM64_IMM32: mulf = {Type::I64, true}; break;
    default: break;
    }
    if (mulf.width != Type::Void && !px.lock && !px.rep && !px.repne &&
        !px.vex && !px.evex &&
        insn.operand_count >= (mulf.from_imm ? 3u : 2u)) {
        verdict.reason = DeclineReason::UnsupportedOperand;
        const auto& dst = insn.operands[0];
        const auto& src = insn.operands[1];
        const Type w = mulf.width;
        const u32 bits = static_cast<u32>(type_bits(w));
        const OperandType reg_type = w == Type::I16 ? OperandType::Reg16
                                   : w == Type::I32 ? OperandType::Reg32
                                                    : OperandType::Reg64;
        const OperandType mem_type = w == Type::I16 ? OperandType::Mem16
                                   : w == Type::I32 ? OperandType::Mem32
                                                    : OperandType::Mem64;
        const bool from_memory = src.type == mem_type;
        if (dst.type == reg_type && dst.reg < 16 &&
            ((src.type == reg_type && src.reg < 16) || from_memory)) {
            const GuestReg reg{static_cast<u8>(dst.reg), w};
            ValueId factor = kInvalidValue;
            if (from_memory) {
                const ValueId address =
                    build_long_mode_ea(builder, src.mem, next_rip, px.address_size);
                if (address != kInvalidValue)
                    factor = builder.load(w, address, kMemFaultState);
            } else {
                factor = builder.gpr_read(GuestReg{static_cast<u8>(src.reg), w});
            }
            if (factor != kInvalidValue) {
                // Both factors as SIGNED 64-bit values. A narrow operand is
                // sign-extended because IMUL is a signed multiply: zero-
                // extending it would give the right low half and the wrong
                // answer to the overflow question.
                const auto widen = [&](ValueId v) {
                    return w == Type::I64 ? v : builder.sext(Type::I64, v);
                };
                const ValueId a = widen(factor);
                const ValueId b = mulf.from_imm
                    ? builder.constant(Type::I64,
                                       static_cast<u64>(insn.operands[2].imm))
                    : widen(builder.gpr_read(reg));
                const ValueId low = builder.binary(Op::Mul, Type::I64, a, b);
                (void)bits;
                // `Imul16`/`Imul32`: flag_src = the full signed product.
                // `Imul64`: flag_src = high half, flag_dst = low half.
                const ValueId written =
                    w == Type::I64 ? low : builder.trunc(w, low);
                const ValueId record_src =
                    w == Type::I64 ? builder.smulh(a, b) : low;
                const FlagState::FlagOp record =
                    w == Type::I16 ? FlagState::FlagOp::Imul16
                    : w == Type::I32 ? FlagState::FlagOp::Imul32
                                     : FlagState::FlagOp::Imul64;
                builder.gpr_write(reg, written);
                const FlagDef def{FlagRepr::InCpuStateRecord, NzcvKind::None,
                                  record, 0, false, false};
                live_flags = builder.def_flags(def, record_src, low);
                return {true, DeclineReason::None};
            }
        }
        return verdict;
    }
    return std::nullopt;
}

}  // namespace vitreo::cpu::jit::ir
