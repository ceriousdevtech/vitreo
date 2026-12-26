// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_rm.hpp
/// @brief The `r/m` operand of a long-mode general-register instruction, at
///        any width.

#pragma once

#include "ir_frontend_internal.hpp"

namespace vitreo::cpu::jit::ir {

[[nodiscard]] inline OperandType reg_operand_type(Type w) noexcept {
    return w == Type::I8  ? OperandType::Reg8
         : w == Type::I16 ? OperandType::Reg16
         : w == Type::I32 ? OperandType::Reg32
                          : OperandType::Reg64;
}

[[nodiscard]] inline OperandType mem_operand_type(Type w) noexcept {
    return w == Type::I8  ? OperandType::Mem8
         : w == Type::I16 ? OperandType::Mem16
         : w == Type::I32 ? OperandType::Mem32
                          : OperandType::Mem64;
}

[[nodiscard]] inline bool is_gpr_operand(const X86Operand& op, Type w) noexcept {
    return op.type == reg_operand_type(w) && op.reg < 16;
}

[[nodiscard]] inline GuestReg gpr_operand(const DecodedInstruction& insn,
                                          const X86Operand& op, Type w) noexcept {
    return GuestReg{narrow_reg_index(insn, op), w};
}

/// The address of the memory operand `op`, or `kInvalidValue` when it is not
/// one of width `w` or cannot be formed.
[[nodiscard]] inline ValueId rm_address(IrBuilder& b, const DecodedInstruction& insn,
                                        const X86Operand& op, Type w, u64 next_rip) {
    if (op.type != mem_operand_type(w)) return kInvalidValue;
    return build_long_mode_ea(b, op.mem, next_rip, insn.prefixes.address_size);
}

/// The value of a register or memory source of width `w`, or `kInvalidValue`.
[[nodiscard]] inline ValueId read_rm(IrBuilder& b, const DecodedInstruction& insn,
                                     const X86Operand& op, Type w, u64 next_rip) {
    if (is_gpr_operand(op, w)) return b.gpr_read(gpr_operand(insn, op, w));
    const ValueId address = rm_address(b, insn, op, w, next_rip);
    return address == kInvalidValue ? kInvalidValue
                                    : b.load(w, address, kMemFaultState);
}

/// `v` as an I32 when it is narrower, unchanged when it is not.
[[nodiscard]] inline ValueId at_least_word(IrBuilder& b, ValueId v, Type w) {
    return w == Type::I8 || w == Type::I16 ? b.zext(Type::I32, v) : v;
}

/// The bits of a constant of type `w`.
[[nodiscard]] inline ValueId constant_of(IrBuilder& b, Type w, u64 bits) {
    const u32 width = static_cast<u32>(type_bits(w));
    return b.constant(w, width == 64 ? bits : bits & ((u64{1} << width) - 1));
}

[[nodiscard]] inline FlagDef flag_record(FlagOp record) noexcept {
    return FlagDef{FlagRepr::InCpuStateRecord, NzcvKind::None, record, 0, false, false};
}

/// The record of a family whose 8/16/32/64-bit members are given in order.
struct RecordFamily {
    FlagOp r8, r16, r32, r64;
    [[nodiscard]] FlagOp at(Type w) const noexcept {
        return w == Type::I8 ? r8 : w == Type::I16 ? r16 : w == Type::I32 ? r32 : r64;
    }
};

}  // namespace vitreo::cpu::jit::ir
