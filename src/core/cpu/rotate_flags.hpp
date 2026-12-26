// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file rotate_flags.hpp
/// @brief Which ROL/ROR forms write OF for a count above one.
///
/// Intel SDM Vol. 2 ROL/ROR leaves OF undefined for counts other than one,
/// and code that reads the flags afterwards sees what the processor really
/// does. Measured on Intel hardware (tools/oracle_probe/
/// rotate_overflow_probe.c, .expected), counts 2..31, 8/16/32-bit:
///  - register operand, immediate count: OF is left unchanged;
///  - register or memory operand, CL count: OF is written (ROL: the top two
///    bits of the original operand differ; ROR: its top bit XOR its bit 0);
///  - MEMORY operand, immediate count: OF is written by that same rule.

#include "core/cpu/decode/decoder.hpp"

namespace vitreo::cpu {

/// True for ROL/ROR r/m, imm8 with a memory destination and a masked count
/// above one: the form whose OF follows the by-CL rule.
[[nodiscard]] constexpr bool rotate_memory_immediate_writes_of(
    const DecodedInstruction& instr) noexcept {
    u8 mask = 31;
    switch (instr.opcode) {
    case Opcode::ROL_RM8_IMM8:  case Opcode::ROR_RM8_IMM8:
    case Opcode::ROL_RM16_IMM8: case Opcode::ROR_RM16_IMM8:
    case Opcode::ROL_RM32_IMM8: case Opcode::ROR_RM32_IMM8:
        break;
    case Opcode::ROL_RM64_IMM8: case Opcode::ROR_RM64_IMM8:
        mask = 63;
        break;
    default:
        return false;
    }
    return instr.operand_count >= 2 && is_memory_operand(instr.operands[0].type) &&
           (static_cast<u8>(instr.operands[1].imm) & mask) > 1;
}

}  // namespace vitreo::cpu
