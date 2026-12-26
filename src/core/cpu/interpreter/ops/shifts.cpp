// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Shift instruction execution (SHL, SHR, SAR) - CPU-017

#include "exec_ops.hpp"
#include "helpers.hpp"

namespace vitreo::cpu::ops {

// Flags the SDM leaves undefined (AF for every non-zero count, OF for a count
// other than 1) take the values Intel processors produce, recorded by
// tools/oracle_probe/scalar_insn_checksum_probe "--all-flags": AF is cleared,
// and OF is what a count of 1 would give for the ORIGINAL operands whatever
// the count is. Code that saves the flags register (PUSHF, LAHF) sees them.

namespace {

/// Get operand byte-size from SHL opcode
u8 shl_op_size(Opcode op) noexcept {
    switch (op) {
        case Opcode::SHL_RM8_1:  case Opcode::SHL_RM8_CL:  case Opcode::SHL_RM8_IMM8:  return 1;
        case Opcode::SHL_RM16_1: case Opcode::SHL_RM16_CL: case Opcode::SHL_RM16_IMM8: return 2;
        case Opcode::SHL_RM32_1: case Opcode::SHL_RM32_CL: case Opcode::SHL_RM32_IMM8: return 4;
        case Opcode::SHL_RM64_1: case Opcode::SHL_RM64_CL: case Opcode::SHL_RM64_IMM8: return 8;
        default: return 4;
    }
}

/// Get operand byte-size from SHR opcode
u8 shr_op_size(Opcode op) noexcept {
    switch (op) {
        case Opcode::SHR_RM8_1:  case Opcode::SHR_RM8_CL:  case Opcode::SHR_RM8_IMM8:  return 1;
        case Opcode::SHR_RM16_1: case Opcode::SHR_RM16_CL: case Opcode::SHR_RM16_IMM8: return 2;
        case Opcode::SHR_RM32_1: case Opcode::SHR_RM32_CL: case Opcode::SHR_RM32_IMM8: return 4;
        case Opcode::SHR_RM64_1: case Opcode::SHR_RM64_CL: case Opcode::SHR_RM64_IMM8: return 8;
        default: return 4;
    }
}

/// Get operand byte-size from SAR opcode
u8 sar_op_size(Opcode op) noexcept {
    switch (op) {
        case Opcode::SAR_RM8_1:  case Opcode::SAR_RM8_CL:  case Opcode::SAR_RM8_IMM8:  return 1;
        case Opcode::SAR_RM16_1: case Opcode::SAR_RM16_CL: case Opcode::SAR_RM16_IMM8: return 2;
        case Opcode::SAR_RM32_1: case Opcode::SAR_RM32_CL: case Opcode::SAR_RM32_IMM8: return 4;
        case Opcode::SAR_RM64_1: case Opcode::SAR_RM64_CL: case Opcode::SAR_RM64_IMM8: return 8;
        default: return 4;
    }
}

/// Mask value to operand size
u64 mask_to_size(u64 value, u8 size) noexcept {
    switch (size) {
        case 1: return static_cast<u8>(value);
        case 2: return static_cast<u16>(value);
        case 4: return static_cast<u32>(value);
        default: return value;
    }
}

/// Update ZF, SF, PF flags based on result and size
void update_zsp_by_size(ExecContext& ctx, u64 result, u8 size) noexcept {
    switch (size) {
        case 1: ctx.cpu.flags.update_zsp<u8>(static_cast<u8>(result));   break;
        case 2: ctx.cpu.flags.update_zsp<u16>(static_cast<u16>(result)); break;
        case 4: ctx.cpu.flags.update_zsp<u32>(static_cast<u32>(result)); break;
        case 8: ctx.cpu.flags.update_zsp<u64>(result);                   break;
        default: break;
    }
}

/// A masked count of zero leaves every flag alone, but the destination is
/// written all the same: a 32-bit register zero-extends in 64-bit mode
/// (tools/oracle_probe/scalar_insn_checksum_probe "shld32"), and a read-only
/// page takes a write fault (tools/oracle_probe/shift_zero_count_write_probe.c,
/// SHL SHR SAR SHLD SHRD in every width).
ExecResult write_unshifted(ExecContext& ctx, const DecodedInstruction& instr,
                           u64 value) noexcept {
    if (write_operand(ctx, instr, 0, value)) return ExecResult::Continue;
    ctx.exception = CpuException::GeneralProtection;
    return ExecResult::Exception;
}

} // anonymous namespace

ExecResult exec_shl(ExecContext& ctx, const DecodedInstruction& instr) noexcept {
    auto dst = read_operand(ctx, instr, 0);
    auto cnt = read_operand(ctx, instr, 1);
    if (!dst || !cnt) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    u8 size = shl_op_size(instr.opcode);
    u8 bits = size * 8;
    u64 value = mask_to_size(dst.value(), size);
    u8 count = static_cast<u8>(cnt.value()) & ((size == 8) ? 63 : 31);
    
    if (count == 0) {
        return write_unshifted(ctx, instr, value);
    }
    
    // CF = last bit shifted out = bit (bits - count) of original value. An
    // 8- or 16-bit operand masks its count to 5 bits, so the count can pass
    // the width; Intel SDM Vol. 2 leaves CF undefined there, every bit has
    // already gone, and CF is 0 (the JIT's Shl8/Shl16 records agree). The
    // guard also keeps the shift amount from going negative, which is UB.
    const bool cf = count <= bits && ((value >> (bits - count)) & 1) != 0;
    
    u64 result = mask_to_size(value << count, size);
    
    // Write result
    auto wr = write_operand(ctx, instr, 0, result);
    if (!wr) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    // Update flags
    ctx.cpu.flags.set_cf(cf);
    update_zsp_by_size(ctx, result, size);
    
    ctx.cpu.flags.set_af(false);
    // OF: the top two bits of the original operand differ (for a count of 1
    // that is the SDM's MSB(result) XOR CF).
    ctx.cpu.flags.set_of((((value >> (bits - 1)) ^ (value >> (bits - 2))) & 1) != 0);
    
    return ExecResult::Continue;
}

ExecResult exec_shr(ExecContext& ctx, const DecodedInstruction& instr) noexcept {
    auto dst = read_operand(ctx, instr, 0);
    auto cnt = read_operand(ctx, instr, 1);
    if (!dst || !cnt) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    u8 size = shr_op_size(instr.opcode);
    u8 bits = size * 8;
    u64 value = mask_to_size(dst.value(), size);
    u8 count = static_cast<u8>(cnt.value()) & ((size == 8) ? 63 : 31);
    
    if (count == 0) {
        return write_unshifted(ctx, instr, value);
    }
    
    // CF = last bit shifted out = bit (count - 1) of original value
    bool cf = (value >> (count - 1)) & 1;
    
    u64 result = mask_to_size(value >> count, size);
    
    // Write result
    auto wr = write_operand(ctx, instr, 0, result);
    if (!wr) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    // Update flags
    ctx.cpu.flags.set_cf(cf);
    update_zsp_by_size(ctx, result, size);
    
    ctx.cpu.flags.set_af(false);
    // OF: MSB of the original operand.
    ctx.cpu.flags.set_of(((value >> (bits - 1)) & 1) != 0);
    
    return ExecResult::Continue;
}

ExecResult exec_sar(ExecContext& ctx, const DecodedInstruction& instr) noexcept {
    auto dst = read_operand(ctx, instr, 0);
    auto cnt = read_operand(ctx, instr, 1);
    if (!dst || !cnt) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    u8 size = sar_op_size(instr.opcode);
    u8 bits = size * 8;
    u64 value = mask_to_size(dst.value(), size);
    u8 count = static_cast<u8>(cnt.value()) & ((size == 8) ? 63 : 31);
    
    if (count == 0) {
        return write_unshifted(ctx, instr, value);
    }
    
    // CF = last bit shifted out.
    // If count >= operand width, all bits shifted out become the sign bit.
    bool cf;
    if (count >= bits) {
        cf = (value >> (bits - 1)) & 1;
    } else {
        cf = (value >> (count - 1)) & 1;
    }
    
    // Arithmetic right shift: sign-extend, shift, then mask
    u64 result;
    switch (size) {
        case 1: {
            i8 sv = static_cast<i8>(value);
            result = static_cast<u8>(sv >> count);
            break;
        }
        case 2: {
            i16 sv = static_cast<i16>(value);
            result = static_cast<u16>(sv >> count);
            break;
        }
        case 4: {
            i32 sv = static_cast<i32>(value);
            result = static_cast<u32>(sv >> count);
            break;
        }
        case 8: {
            i64 sv = static_cast<i64>(value);
            result = static_cast<u64>(sv >> count);
            break;
        }
        default:
            result = 0;
            break;
    }
    
    // Write result
    auto wr = write_operand(ctx, instr, 0, result);
    if (!wr) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    // Update flags
    ctx.cpu.flags.set_cf(cf);
    update_zsp_by_size(ctx, result, size);
    
    ctx.cpu.flags.set_af(false);
    ctx.cpu.flags.set_of(false);
    
    return ExecResult::Continue;
}

/// Get operand byte-size from SHLD opcode
u8 shld_op_size(Opcode op) noexcept {
    switch (op) {
        case Opcode::SHLD_RM16_R16_IMM8: case Opcode::SHLD_RM16_R16_CL: return 2;
        case Opcode::SHLD_RM32_R32_IMM8: case Opcode::SHLD_RM32_R32_CL: return 4;
        case Opcode::SHLD_RM64_R64_IMM8: case Opcode::SHLD_RM64_R64_CL: return 8;
        default: return 4;
    }
}

ExecResult exec_shld(ExecContext& ctx, const DecodedInstruction& instr) noexcept {
    // SHLD dest, src, count: shift dest left by count, filling from src
    auto dst = read_operand(ctx, instr, 0);
    auto src = read_operand(ctx, instr, 1);
    auto cnt = read_operand(ctx, instr, 2);
    if (!dst || !src || !cnt) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    u8 size = shld_op_size(instr.opcode);
    u8 bits = size * 8;
    u64 dest_val = mask_to_size(dst.value(), size);
    u64 src_val = mask_to_size(src.value(), size);
    u8 count = static_cast<u8>(cnt.value()) & ((size == 8) ? 63 : 31);
    
    if (count == 0) {
        return write_unshifted(ctx, instr, dest_val);
    }
    
    // For SHLD: result = (dest << count) | (src >> (bits - count))
    // CF = last bit shifted out = bit (bits - count) of dest.
    // A 16-bit operand can have a count of 17..31, where the SDM leaves the
    // result and flags undefined; the processor shifts the 48-bit value
    // dest:src:dest (probe cases "shld16", "shld16_20").
    bool cf;
    u64 result;
    if (count > bits) {
        const u64 wide = (dest_val << 32) | (src_val << 16) | dest_val;
        result = (wide << count) >> 32;
        cf = ((wide >> (48 - count)) & 1) != 0;
    } else if (count == bits) {
        result = src_val;
        cf = (dest_val & 1) != 0;
    } else {
        result = (dest_val << count) | (src_val >> (bits - count));
        cf = ((dest_val >> (bits - count)) & 1) != 0;
    }
    result = mask_to_size(result, size);
    
    auto wr = write_operand(ctx, instr, 0, result);
    if (!wr) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    ctx.cpu.flags.set_cf(cf);
    update_zsp_by_size(ctx, result, size);
    
    ctx.cpu.flags.set_af(false);
    // OF: the top two bits of the original destination differ (the sign
    // change of a count of 1), for the CL and the immediate form alike.
    ctx.cpu.flags.set_of((((dest_val >> (bits - 1)) ^ (dest_val >> (bits - 2))) & 1) != 0);
    
    return ExecResult::Continue;
}

/// Get operand byte-size from SHRD opcode
u8 shrd_op_size(Opcode op) noexcept {
    switch (op) {
        case Opcode::SHRD_RM16_R16_IMM8: case Opcode::SHRD_RM16_R16_CL: return 2;
        case Opcode::SHRD_RM32_R32_IMM8: case Opcode::SHRD_RM32_R32_CL: return 4;
        case Opcode::SHRD_RM64_R64_IMM8: case Opcode::SHRD_RM64_R64_CL: return 8;
        default: return 4;
    }
}

ExecResult exec_shrd(ExecContext& ctx, const DecodedInstruction& instr) noexcept {
    // SHRD dest, src, count: shift dest right by count, filling from src
    auto dst = read_operand(ctx, instr, 0);
    auto src = read_operand(ctx, instr, 1);
    auto cnt = read_operand(ctx, instr, 2);
    if (!dst || !src || !cnt) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    u8 size = shrd_op_size(instr.opcode);
    u8 bits = size * 8;
    u64 dest_val = mask_to_size(dst.value(), size);
    u64 src_val = mask_to_size(src.value(), size);
    u8 count = static_cast<u8>(cnt.value()) & ((size == 8) ? 63 : 31);
    
    if (count == 0) {
        return write_unshifted(ctx, instr, dest_val);
    }
    
    // For SHRD: result = (dest >> count) | (src << (bits - count))
    // CF = last bit shifted out = bit (count - 1) of dest. A 16-bit count of
    // 17..31 shifts the 48-bit value dest:src:dest, as for SHLD.
    bool cf;
    u64 result;
    if (count > bits) {
        const u64 wide = (dest_val << 32) | (src_val << 16) | dest_val;
        result = wide >> count;
        cf = ((wide >> (count - 1)) & 1) != 0;
    } else if (count == bits) {
        result = src_val;
        cf = ((dest_val >> (bits - 1)) & 1) != 0;
    } else {
        result = (dest_val >> count) | (src_val << (bits - count));
        cf = ((dest_val >> (count - 1)) & 1) != 0;
    }
    result = mask_to_size(result, size);
    
    auto wr = write_operand(ctx, instr, 0, result);
    if (!wr) {
        ctx.exception = CpuException::GeneralProtection;
        return ExecResult::Exception;
    }
    
    ctx.cpu.flags.set_cf(cf);
    update_zsp_by_size(ctx, result, size);
    
    ctx.cpu.flags.set_af(false);
    // OF: MSB of the original destination XOR the bit a count of 1 would
    // shift in (bit 0 of the source).
    ctx.cpu.flags.set_of((((dest_val >> (bits - 1)) ^ src_val) & 1) != 0);
    
    return ExecResult::Continue;
}

} // namespace vitreo::cpu::ops
