// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

#include "flags.hpp"
#include "flag_materialization.hpp"
#include "vitreo/types.hpp"

#include <array>
#include <atomic>
#include <cstdlib>

namespace vitreo::cpu {

/// Standalone lazy flag evaluation state extracted from CpuState.
/// Instead of computing all 6 flags after every ALU instruction,
/// stores the operation type and operands. Flags are computed on demand
/// only when read (Jcc, CMOVcc, SETcc, ADC, SBB, PUSHF).
struct FlagState {
    enum class FlagOp : u8 {
        None = 0,   // flags.rflags is authoritative (interpreter mode)
        Add8,  Add16,  Add32,  Add64,
        Sub8,  Sub16,  Sub32,  Sub64,
        And8,  And16,  And32,  And64,
        Or8,   Or16,   Or32,   Or64,
        Xor8,  Xor16,  Xor32,  Xor64,
        Inc8,  Inc16,  Inc32,  Inc64,
        Dec8,  Dec16,  Dec32,  Dec64,
        Shl8,  Shl16,  Shl32,  Shl64,  Shl64_1,
        Shr8,  Shr16,  Shr32,  Shr64,  Shr64_1,
        Sar8,  Sar16,  Sar32,  Sar64,  Sar64_1,
        Neg8,  Neg16,  Neg32,  Neg64,
        Mul32, Imul16, Imul32, Imul64, Imul8,
        Sbb8,  // flag_src = (cf_in << 32) | src; flag_dst = result
        Sbb16, // flag_src = (cf_in << 32) | src; flag_dst = result
        Sbb32, // flag_src = (cf_in << 32) | src; flag_dst = result
        Adc32, // flag_src = (cf_in << 32) | src; flag_dst = result
        Adc8,  // flag_src = (cf_in << 32) | src; flag_dst = result
        Adc16, // flag_src = (cf_in << 32) | src; flag_dst = result
        // ROL/ROR 64-bit. flag_dst = result.
        //   _1 variants are by-1 (both CF and OF defined).
        //   Multi-bit variants only define CF; OF is left unchanged.
        Rol64, Rol64_1,
        Ror64, Ror64_1,
        // Unsigned multiplies beside Mul32 (new values go at the end;
        // kMaxFlagOpByte in linear_fault_rip_map.cpp names the last one).
        Mul8,   // flag_src = the 16-bit product (AX)
        Mul16,  // flag_src = the 32-bit product (DX:AX)
        Mul64,  // flag_src = high 64 bits (RDX), flag_dst = low 64 bits (RAX)
        // No narrow or 32-bit rotate records, deliberately. A rotate is a
        // PARTIAL flag writer -- it moves CF and OF and leaves ZF/SF/PF/AF
        // exactly as they were -- and a lazy record cannot express that: only
        // one record survives, so publishing a rotate would discard the
        // pending record a preceding instruction owed, and ZSP would
        // materialize from stale rflags. The stencil compiler writes CF/OF
        // directly and installs `cf_overlay`/`of_overlay` for precisely this
        // reason. Adding records here without overlay support would look
        // complete and be wrong.
    };

    FlagOp flag_op{FlagOp::None};
    u64 flag_src{0};            // Source operand (b for add/sub)
    u64 flag_dst{0};            // Result value

    // Flags the SDM leaves "undefined" still get one repeatable value from a
    // processor, and code that saves the flags register (PUSHF, LAHF, SETcc
    // on such a flag) can depend on it. The records below produce the values
    // Intel processors do, as tools/oracle_probe/scalar_insn_checksum_probe
    // "--all-flags" records them:
    //   shifts      AF = 0; OF = what a count of 1 gives for the ORIGINAL
    //               operand, whatever the count (SHL: its top two bits
    //               differ; SHR: its top bit; SAR: 0);
    //   MUL / IMUL  SF and PF of the low half of the product, ZF = AF = 0.

    /// All six status flags after a multiply. `low` is the low half of the
    /// product, `bits` its width.
    static void set_multiply_flags(Flags& flags, bool overflow, u64 low,
                                   u32 bits) noexcept {
        flags.set_cf(overflow);
        flags.set_of(overflow);
        flags.set_sf(((low >> (bits - 1)) & 1u) != 0);
        flags.set_zf(false);
        flags.set_af(false);
        flags.set_pf(__builtin_parity(static_cast<u8>(low)) == 0);
    }

    /// Materialize lazy flags into the provided Flags struct.
    /// After this call flag_op == FlagOp::None.
    void materialize(Flags& flags) noexcept {
        if (flag_op == FlagOp::None) return;

        u32 src32 = static_cast<u32>(flag_src);
        u32 dst32 = static_cast<u32>(flag_dst);

        switch (flag_op) {
        case FlagOp::Add8:
            detail::materialize_integer_flags<FlagOp::Add8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Add32:
            detail::materialize_integer_flags<FlagOp::Add32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sub32:
            detail::materialize_integer_flags<FlagOp::Sub32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sbb8:
            detail::materialize_integer_flags<FlagOp::Sbb8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sbb16:
            detail::materialize_integer_flags<FlagOp::Sbb16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sbb32:
            detail::materialize_integer_flags<FlagOp::Sbb32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Adc8:
            detail::materialize_integer_flags<FlagOp::Adc8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Adc16:
            detail::materialize_integer_flags<FlagOp::Adc16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Adc32:
            detail::materialize_integer_flags<FlagOp::Adc32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sub8:
            detail::materialize_integer_flags<FlagOp::Sub8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::And8:
            detail::materialize_integer_flags<FlagOp::And8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Or8:
            detail::materialize_integer_flags<FlagOp::Or8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Xor8:
            detail::materialize_integer_flags<FlagOp::Xor8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::And32:
            detail::materialize_integer_flags<FlagOp::And32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Or32:
            detail::materialize_integer_flags<FlagOp::Or32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Xor32:
            detail::materialize_integer_flags<FlagOp::Xor32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Inc8:
            detail::materialize_integer_flags<FlagOp::Inc8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Inc16:
            detail::materialize_integer_flags<FlagOp::Inc16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Inc32:
            detail::materialize_integer_flags<FlagOp::Inc32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Dec8:
            detail::materialize_integer_flags<FlagOp::Dec8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Dec16:
            detail::materialize_integer_flags<FlagOp::Dec16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Dec32:
            detail::materialize_integer_flags<FlagOp::Dec32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Neg32:
            detail::materialize_integer_flags<FlagOp::Neg32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Neg8:
            detail::materialize_integer_flags<FlagOp::Neg8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Neg16:
            detail::materialize_integer_flags<FlagOp::Neg16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Add16:
            detail::materialize_integer_flags<FlagOp::Add16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sub16:
            detail::materialize_integer_flags<FlagOp::Sub16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::And16:
            detail::materialize_integer_flags<FlagOp::And16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Or16:
            detail::materialize_integer_flags<FlagOp::Or16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Xor16:
            detail::materialize_integer_flags<FlagOp::Xor16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Add64:
            detail::materialize_integer_flags<FlagOp::Add64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sub64:
            detail::materialize_integer_flags<FlagOp::Sub64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::And64:
            detail::materialize_integer_flags<FlagOp::And64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Or64:
            detail::materialize_integer_flags<FlagOp::Or64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Xor64:
            detail::materialize_integer_flags<FlagOp::Xor64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Inc64:
            detail::materialize_integer_flags<FlagOp::Inc64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Dec64:
            detail::materialize_integer_flags<FlagOp::Dec64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Neg64:
            detail::materialize_integer_flags<FlagOp::Neg64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shl32:
            detail::materialize_shift_flags<FlagOp::Shl32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shr32:
            detail::materialize_shift_flags<FlagOp::Shr32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sar32:
            detail::materialize_shift_flags<FlagOp::Sar32>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shr16:
            detail::materialize_shift_flags<FlagOp::Shr16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shl16:
            detail::materialize_shift_flags<FlagOp::Shl16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sar16:
            detail::materialize_shift_flags<FlagOp::Sar16>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shr8:
            detail::materialize_shift_flags<FlagOp::Shr8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shl8:
            detail::materialize_shift_flags<FlagOp::Shl8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sar8:
            detail::materialize_shift_flags<FlagOp::Sar8>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shl64:
            detail::materialize_shift_flags<FlagOp::Shl64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shr64:
            detail::materialize_shift_flags<FlagOp::Shr64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sar64:
            detail::materialize_shift_flags<FlagOp::Sar64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shl64_1:
            detail::materialize_shift_flags<FlagOp::Shl64_1>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Shr64_1:
            detail::materialize_shift_flags<FlagOp::Shr64_1>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Sar64_1:
            detail::materialize_shift_flags<FlagOp::Sar64_1>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Rol64:
            detail::materialize_shift_flags<FlagOp::Rol64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Rol64_1:
            detail::materialize_shift_flags<FlagOp::Rol64_1>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Ror64:
            detail::materialize_shift_flags<FlagOp::Ror64>(flags, flag_src, flag_dst);
            break;
        case FlagOp::Ror64_1:
            detail::materialize_shift_flags<FlagOp::Ror64_1>(flags, flag_src, flag_dst);
            break;
        // --- MUL ---
        case FlagOp::Mul32: {
            // flag_src = low32 (EAX), flag_dst = high32 (EDX)
            set_multiply_flags(flags, dst32 != 0, src32, 32);
            break;
        }
        // --- IMUL ---
        case FlagOp::Imul8: {
            // flag_src = full signed product of the two 8-bit operands.
            // Intel SDM Vol. 2A, IMUL r/m8: CF/OF when truncating to AL
            // changes the signed value; other flags undefined.
            i64 full = static_cast<i64>(flag_src);
            i8 lo = static_cast<i8>(static_cast<u8>(flag_src));
            bool overflow = (full != static_cast<i64>(lo));
            set_multiply_flags(flags, overflow, static_cast<u8>(lo), 8);
            break;
        }
        case FlagOp::Imul16: {
            // flag_src = full signed product of the two 16-bit operands.
            // Intel SDM Vol. 2A, IMUL: CF/OF are set when truncating the
            // product to 16 bits changes its signed value; other flags are
            // undefined and therefore retain their prior values here.
            i64 full = static_cast<i64>(flag_src);
            i16 lo = static_cast<i16>(static_cast<u16>(flag_src));
            bool overflow = (full != static_cast<i64>(lo));
            set_multiply_flags(flags, overflow, static_cast<u16>(lo), 16);
            break;
        }
        case FlagOp::Imul32: {
            // flag_src = full 64-bit signed result
            // Intel: two/three-operand IMUL only defines CF and OF.
            // SF/ZF/PF/AF are undefined -- leave them unchanged.
            i64 full = static_cast<i64>(flag_src);
            i32 lo = static_cast<i32>(static_cast<u32>(flag_src));
            bool overflow = (full != static_cast<i64>(lo));
            set_multiply_flags(flags, overflow, static_cast<u32>(lo), 32);
            break;
        }
        case FlagOp::Imul64: {
            // flag_src = high 64 bits (SMULH), flag_dst = low 64 bits (MUL)
            // Intel: two/three-operand IMUL only defines CF and OF.
            // SF/ZF/PF/AF are undefined -- leave them unchanged.
            i64 hi = static_cast<i64>(flag_src);
            i64 lo = static_cast<i64>(flag_dst);
            bool overflow = (hi != (lo >> 63));
            set_multiply_flags(flags, overflow, flag_dst, 64);
            break;
        }
        case FlagOp::Mul8:
            set_multiply_flags(flags, (flag_src & 0xFF00u) != 0,
                               static_cast<u8>(flag_src), 8);
            break;
        case FlagOp::Mul16:
            set_multiply_flags(flags, (flag_src & 0xFFFF0000u) != 0,
                               static_cast<u16>(flag_src), 16);
            break;
        case FlagOp::Mul64:
            set_multiply_flags(flags, flag_src != 0, flag_dst, 64);
            break;
        default:
            // Unreachable in JIT -- interpreter writes flags directly.
            break;
        }

        flag_op = FlagOp::None;
    }

    // ====================================================================
    // Direct condition evaluation
    // ====================================================================
    // Jcc/SETcc/CMOVcc read one or two flag bits, but materialize() computes
    // all six and does a read-modify-write on rflags. On flag-dense guest code
    // (hash and decompression inner loops) that difference dominates JIT CPU
    // time. The queries below derive only the bits a condition needs and leave
    // the lazy state untouched, so a later full read still materializes exactly
    // the same values.
    //
    // Every query returns -1 when the recorded op does not determine that bit,
    // in which case the caller must fall back to materialize(). "Does not
    // determine" covers three cases that must not be guessed at: Intel leaves
    // the flag undefined (MUL/IMUL result flags), Intel leaves it unchanged
    // (ROL/ROR ZF/SF/PF, multi-bit rotate OF, a shift with count 0), or this
    // lazy encoding simply does not record enough to recover it (Shl64/Shr64/
    // Sar64 carry out). In all of those materialize() leaves the prior rflags
    // bit in place, which only the caller can read.

    /// Shift count, as recorded in the high half of flag_dst by the
    /// Shl32/Shr32/Sar32/Shr16/Shr8 lazy encodings.
    [[nodiscard]] u32 shift_count() const noexcept {
        return static_cast<u32>(flag_dst >> 32) & 31u;
    }

    /// Width in bits of the architectural result recorded in flag_dst, or 0
    /// when ZF/SF/PF do not follow from it.
    [[nodiscard]] u32 result_width() const noexcept {
        switch (flag_op) {
        case FlagOp::Add8:  case FlagOp::Sub8:
        case FlagOp::And8:  case FlagOp::Or8:  case FlagOp::Xor8:
        case FlagOp::Inc8:  case FlagOp::Dec8:
        case FlagOp::Sbb8:
        case FlagOp::Adc8:
        case FlagOp::Neg8:
            return 8;
        case FlagOp::Shl8: case FlagOp::Sar8: case FlagOp::Shr8:
            return shift_count() == 0 ? 0 : 8;
        case FlagOp::Add16: case FlagOp::Sub16:
        case FlagOp::And16: case FlagOp::Or16: case FlagOp::Xor16:
        case FlagOp::Inc16: case FlagOp::Dec16:
        case FlagOp::Sbb16:
        case FlagOp::Adc16:
        case FlagOp::Neg16:
            return 16;
        case FlagOp::Shl16: case FlagOp::Sar16: case FlagOp::Shr16:
            return shift_count() == 0 ? 0 : 16;
        case FlagOp::Add32: case FlagOp::Sub32:
        case FlagOp::And32: case FlagOp::Or32: case FlagOp::Xor32:
        case FlagOp::Inc32: case FlagOp::Dec32: case FlagOp::Neg32:
        case FlagOp::Sbb32: case FlagOp::Adc32:
            return 32;
        case FlagOp::Shl32: case FlagOp::Shr32: case FlagOp::Sar32:
            return shift_count() == 0 ? 0 : 32;
        case FlagOp::Add64: case FlagOp::Sub64:
        case FlagOp::And64: case FlagOp::Or64: case FlagOp::Xor64:
        case FlagOp::Inc64: case FlagOp::Dec64: case FlagOp::Neg64:
        case FlagOp::Shl64: case FlagOp::Shr64: case FlagOp::Sar64:
        case FlagOp::Shl64_1: case FlagOp::Shr64_1: case FlagOp::Sar64_1:
            return 64;
        default:
            // None; Mul32/Imul* (result flags undefined); Rol*/Ror*
            // (unchanged).
            return 0;
        }
    }

    /// The architectural result, masked to `width` bits.
    [[nodiscard]] u64 result_bits(u32 width) const noexcept {
        return width == 64 ? flag_dst : (flag_dst & ((1ull << width) - 1));
    }

    /// CF, or -1 when the lazy state does not determine it.
    [[nodiscard]] int try_cf() const noexcept {
        const u64 s = flag_src;
        const u64 r = flag_dst;
        switch (flag_op) {
        // ADD: update_flags_add computes cf = result < original.
        case FlagOp::Add8: {
            const u8 b = static_cast<u8>(s), res = static_cast<u8>(r);
            return res < static_cast<u8>(res - b);
        }
        case FlagOp::Add16: {
            const u16 b = static_cast<u16>(s), res = static_cast<u16>(r);
            return res < static_cast<u16>(res - b);
        }
        case FlagOp::Add32: {
            const u32 b = static_cast<u32>(s), res = static_cast<u32>(r);
            return res < static_cast<u32>(res - b);
        }
        case FlagOp::Add64:
            return r < static_cast<u64>(r - s);
        // SUB: update_flags_sub computes cf = original < src (borrow).
        case FlagOp::Sub8: {
            const u8 b = static_cast<u8>(s), res = static_cast<u8>(r);
            return static_cast<u8>(res + b) < b;
        }
        case FlagOp::Sub16: {
            const u16 b = static_cast<u16>(s), res = static_cast<u16>(r);
            return static_cast<u16>(res + b) < b;
        }
        case FlagOp::Sub32: {
            const u32 b = static_cast<u32>(s), res = static_cast<u32>(r);
            return static_cast<u32>(res + b) < b;
        }
        case FlagOp::Sub64:
            return static_cast<u64>(r + s) < s;
        // Logic clears CF. The narrow shifts used to be grouped here because
        // they reused the logic materializer; they carry a real bit out now.
        case FlagOp::And8:  case FlagOp::And16:
        case FlagOp::And32: case FlagOp::And64:
        case FlagOp::Or8:   case FlagOp::Or16:
        case FlagOp::Or32:  case FlagOp::Or64:
        case FlagOp::Xor8:  case FlagOp::Xor16:
        case FlagOp::Xor32: case FlagOp::Xor64:
            return 0;
        // Narrow SHL/SAR. A zero count changes nothing, so the lazy state does
        // not determine CF and the caller must keep what it has.
        case FlagOp::Shl8: {
            const u32 cnt = shift_count();
            if (cnt == 0) return -1;
            return cnt <= 8u && ((static_cast<u8>(s) >> (8u - cnt)) & 1u) != 0;
        }
        case FlagOp::Shl16: {
            const u32 cnt = shift_count();
            if (cnt == 0) return -1;
            return cnt <= 16u && ((static_cast<u16>(s) >> (16u - cnt)) & 1u) != 0;
        }
        case FlagOp::Sar8: {
            const u32 cnt = shift_count();
            if (cnt == 0) return -1;
            return ((static_cast<u8>(s) >> (cnt <= 8u ? cnt - 1u : 7u)) & 1u) != 0;
        }
        case FlagOp::Sar16: {
            const u32 cnt = shift_count();
            if (cnt == 0) return -1;
            return ((static_cast<u16>(s) >> (cnt <= 16u ? cnt - 1u : 15u)) & 1u) != 0;
        }
        // INC/DEC preserve CF; the incoming value rides in flag_src bit 32.
        case FlagOp::Inc8:  case FlagOp::Inc16:
        case FlagOp::Inc32: case FlagOp::Inc64:
        case FlagOp::Dec8:  case FlagOp::Dec16:
        case FlagOp::Dec32: case FlagOp::Dec64:
            return static_cast<int>((s >> 32) & 1u);
        // NEG: CF = (source != 0) at the operand's width (Intel SDM Vol. 2).
        case FlagOp::Neg8:
            return static_cast<u8>(s) != 0;
        case FlagOp::Neg16:
            return static_cast<u16>(s) != 0;
        case FlagOp::Neg32:
            return static_cast<u32>(s) != 0;
        case FlagOp::Neg64:
            return s != 0;
        // Shifts: CF is the last bit shifted out, undefined at count 0 --
        // where materialize() leaves the prior CF in place.
        case FlagOp::Shl32: {
            const u32 c = shift_count();
            if (c == 0) return -1;
            return static_cast<int>((static_cast<u32>(s) >> (32u - c)) & 1u);
        }
        case FlagOp::Shr32: case FlagOp::Sar32: {
            const u32 c = shift_count();
            if (c == 0) return -1;
            return static_cast<int>((static_cast<u32>(s) >> (c - 1u)) & 1u);
        }
        case FlagOp::Shr16: {
            const u32 c = shift_count();
            if (c == 0) return -1;
            return c <= 16u &&
                   ((static_cast<u16>(s) >> (c - 1u)) & 1u) != 0;
        }
        case FlagOp::Shr8: {
            const u32 c = shift_count();
            if (c == 0) return -1;
            return c <= 8u &&
                   ((static_cast<u8>(s) >> (c - 1u)) & 1u) != 0;
        }
        case FlagOp::Shl64_1:
            return static_cast<int>((s >> 63) & 1u);
        case FlagOp::Shr64_1: case FlagOp::Sar64_1:
            return static_cast<int>(s & 1u);
        case FlagOp::Sbb8: {
            const u8 src = static_cast<u8>(s);
            const u8 cf_in = static_cast<u8>(s >> 32);
            const u8 res = static_cast<u8>(r);
            const u8 a = static_cast<u8>(res + src + cf_in);
            return static_cast<u16>(a) < static_cast<u16>(src) + cf_in;
        }
        case FlagOp::Sbb16: {
            const u16 src = static_cast<u16>(s);
            const u16 cf_in = static_cast<u16>(s >> 32);
            const u16 res = static_cast<u16>(r);
            const u16 a = static_cast<u16>(res + src + cf_in);
            return static_cast<u32>(a) < static_cast<u32>(src) + cf_in;
        }
        case FlagOp::Sbb32: {
            const u32 src = static_cast<u32>(s);
            const u32 cf_in = static_cast<u32>(s >> 32);
            const u32 res = static_cast<u32>(r);
            const u32 a = res + src + cf_in;
            return static_cast<u64>(a) < static_cast<u64>(src) + cf_in;
        }
        case FlagOp::Adc8: {
            const u8 src = static_cast<u8>(s);
            const u8 cf_in = static_cast<u8>(s >> 32);
            const u8 res = static_cast<u8>(r);
            const u8 a = static_cast<u8>(res - src - cf_in);
            return static_cast<u16>(a) + src + cf_in > 0xFF;
        }
        case FlagOp::Adc16: {
            const u16 src = static_cast<u16>(s);
            const u16 cf_in = static_cast<u16>(s >> 32);
            const u16 res = static_cast<u16>(r);
            const u16 a = static_cast<u16>(res - src - cf_in);
            return static_cast<u32>(a) + src + cf_in > 0xFFFF;
        }
        case FlagOp::Adc32: {
            const u32 src = static_cast<u32>(s);
            const u32 cf_in = static_cast<u32>(s >> 32);
            const u32 res = static_cast<u32>(r);
            const u32 a = res - src - cf_in;
            return static_cast<u64>(a) + src + cf_in > 0xFFFFFFFFull;
        }
        case FlagOp::Mul32:
            return static_cast<u32>(r) != 0;
        case FlagOp::Imul8: {
            const i64 full = static_cast<i64>(s);
            return full != static_cast<i64>(
                               static_cast<i8>(static_cast<u8>(s)));
        }
        case FlagOp::Imul16: {
            const i64 full = static_cast<i64>(s);
            return full != static_cast<i64>(
                               static_cast<i16>(static_cast<u16>(s)));
        }
        case FlagOp::Imul32: {
            const i64 full = static_cast<i64>(s);
            return full != static_cast<i64>(
                               static_cast<i32>(static_cast<u32>(s)));
        }
        case FlagOp::Imul64:
            return static_cast<i64>(s) != (static_cast<i64>(r) >> 63);
        case FlagOp::Rol64: case FlagOp::Rol64_1:
            return static_cast<int>(r & 1u);
        case FlagOp::Ror64: case FlagOp::Ror64_1:
            return static_cast<int>((r >> 63) & 1u);
        case FlagOp::Mul8:
            return (s & 0xFF00u) != 0;
        case FlagOp::Mul16:
            return (s & 0xFFFF0000u) != 0;
        case FlagOp::Mul64:
            return s != 0;
        default:
            // None; Shl64/Shr64/Sar64 (carry out not recorded -- the
            // publisher writes it to rflags.CF and cf_overlay).
            return -1;
        }
    }

    /// OF, or -1 when the lazy state does not determine it.
    [[nodiscard]] int try_of() const noexcept {
        const u64 s = flag_src;
        const u64 r = flag_dst;
        switch (flag_op) {
        case FlagOp::Add8:
            return of_add<u8>(static_cast<u8>(r) - static_cast<u8>(s),
                              static_cast<u8>(s), static_cast<u8>(r));
        case FlagOp::Add16:
            return of_add<u16>(static_cast<u16>(r) - static_cast<u16>(s),
                               static_cast<u16>(s), static_cast<u16>(r));
        case FlagOp::Add32:
            return of_add<u32>(static_cast<u32>(r) - static_cast<u32>(s),
                               static_cast<u32>(s), static_cast<u32>(r));
        case FlagOp::Add64:
            return of_add<u64>(r - s, s, r);
        case FlagOp::Sub8:
            return of_sub<u8>(static_cast<u8>(r) + static_cast<u8>(s),
                              static_cast<u8>(s), static_cast<u8>(r));
        case FlagOp::Sub16:
            return of_sub<u16>(static_cast<u16>(r) + static_cast<u16>(s),
                               static_cast<u16>(s), static_cast<u16>(r));
        case FlagOp::Sub32:
            return of_sub<u32>(static_cast<u32>(r) + static_cast<u32>(s),
                               static_cast<u32>(s), static_cast<u32>(r));
        case FlagOp::Sub64:
            return of_sub<u64>(r + s, s, r);
        case FlagOp::And8:  case FlagOp::And16:
        case FlagOp::And32: case FlagOp::And64:
        case FlagOp::Or8:   case FlagOp::Or16:
        case FlagOp::Or32:  case FlagOp::Or64:
        case FlagOp::Xor8:  case FlagOp::Xor16:
        case FlagOp::Xor32: case FlagOp::Xor64:
        case FlagOp::Sar64_1:
            return 0;
        // SAR clears OF for a by-1 shift and leaves it undefined above that;
        // `materialize` settles on 0 either way. SHL's OF is the result's sign
        // against the carry out, which only a by-1 shift defines.
        case FlagOp::Sar8: case FlagOp::Sar16:
            return shift_count() == 0 ? -1 : 0;
        case FlagOp::Shl8: {
            if (shift_count() == 0) return -1;
            return (((static_cast<u8>(s) >> 7u) ^ (static_cast<u8>(s) >> 6u)) & 1u) != 0;
        }
        case FlagOp::Shl16: {
            if (shift_count() == 0) return -1;
            return (((static_cast<u16>(s) >> 15u) ^ (static_cast<u16>(s) >> 14u)) & 1u) != 0;
        }
        // INC/DEC: an add of 1 / subtract of 1. The 8/16/32-bit encodings
        // carry the pre-op value in the low half of flag_src and materialize()
        // uses it directly; only the 64-bit forms rederive it as result -+ 1.
        // Mirror that split exactly so the two paths cannot disagree.
        case FlagOp::Inc8:
            return of_add<u8>(static_cast<u8>(s), 1u, static_cast<u8>(r));
        case FlagOp::Inc16:
            return of_add<u16>(static_cast<u16>(s), 1u, static_cast<u16>(r));
        case FlagOp::Inc32:
            return of_add<u32>(static_cast<u32>(s), 1u, static_cast<u32>(r));
        case FlagOp::Inc64:
            return of_add<u64>(r - 1u, 1u, r);
        case FlagOp::Dec8:
            return of_sub<u8>(static_cast<u8>(s), 1u, static_cast<u8>(r));
        case FlagOp::Dec16:
            return of_sub<u16>(static_cast<u16>(s), 1u, static_cast<u16>(r));
        case FlagOp::Dec32:
            return of_sub<u32>(static_cast<u32>(s), 1u, static_cast<u32>(r));
        case FlagOp::Dec64:
            return of_sub<u64>(r + 1u, 1u, r);
        // NEG is a subtract from zero.
        case FlagOp::Neg8:
            return of_sub<u8>(0u, static_cast<u8>(s), static_cast<u8>(r));
        case FlagOp::Neg16:
            return of_sub<u16>(0u, static_cast<u16>(s), static_cast<u16>(r));
        case FlagOp::Neg32:
            return of_sub<u32>(0u, static_cast<u32>(s), static_cast<u32>(r));
        case FlagOp::Neg64:
            return of_sub<u64>(0u, s, r);
        // Shifts define OF only at count 1; materialize() leaves the prior
        // OF in place otherwise for Shr8/Shr16, and clears it for the 32-bit
        // forms, so those two groups differ.
        case FlagOp::Shl32: {
            if (shift_count() == 0) return -1;
            return static_cast<int>(((static_cast<u32>(s) >> 31) ^
                                     (static_cast<u32>(s) >> 30)) & 1u);
        }
        case FlagOp::Shr32: {
            if (shift_count() == 0) return -1;
            return static_cast<int>((static_cast<u32>(s) >> 31) & 1u);
        }
        case FlagOp::Sar32:
            return shift_count() == 0 ? -1 : 0;
        case FlagOp::Shr16: {
            if (shift_count() == 0) return -1;
            return static_cast<int>((static_cast<u16>(s) >> 15) & 1u);
        }
        case FlagOp::Shr8: {
            if (shift_count() == 0) return -1;
            return static_cast<int>((static_cast<u8>(s) >> 7) & 1u);
        }
        case FlagOp::Shl64:
            return static_cast<int>(((s >> 63) ^ (s >> 62)) & 1u);
        case FlagOp::Shr64:
            return static_cast<int>((s >> 63) & 1u);
        case FlagOp::Sar64:
            return 0;
        case FlagOp::Shl64_1:
            return static_cast<int>(((s >> 63) ^ (r >> 63)) & 1u);
        case FlagOp::Shr64_1:
            return static_cast<int>((s >> 63) & 1u);
        case FlagOp::Sbb8: {
            const u8 src = static_cast<u8>(s);
            const u8 cf_in = static_cast<u8>(s >> 32);
            const u8 res = static_cast<u8>(r);
            const u8 a = static_cast<u8>(res + src + cf_in);
            return ((a ^ src) & (a ^ res) & u8(0x80)) != 0;
        }
        case FlagOp::Sbb16: {
            const u16 src = static_cast<u16>(s);
            const u16 cf_in = static_cast<u16>(s >> 32);
            const u16 res = static_cast<u16>(r);
            const u16 a = static_cast<u16>(res + src + cf_in);
            return ((a ^ src) & (a ^ res) & (u16(1) << 15)) != 0;
        }
        case FlagOp::Sbb32: {
            const u32 src = static_cast<u32>(s);
            const u32 cf_in = static_cast<u32>(s >> 32);
            const u32 res = static_cast<u32>(r);
            const u32 a = res + src + cf_in;
            return ((a ^ src) & (a ^ res) & (u32(1) << 31)) != 0;
        }
        case FlagOp::Adc8: {
            const u8 src = static_cast<u8>(s);
            const u8 cf_in = static_cast<u8>(s >> 32);
            const u8 res = static_cast<u8>(r);
            const u8 a = static_cast<u8>(res - src - cf_in);
            return ((a ^ res) & (src ^ res) & u8(0x80)) != 0;
        }
        case FlagOp::Adc16: {
            const u16 src = static_cast<u16>(s);
            const u16 cf_in = static_cast<u16>(s >> 32);
            const u16 res = static_cast<u16>(r);
            const u16 a = static_cast<u16>(res - src - cf_in);
            return ((a ^ res) & (src ^ res) & (u16(1) << 15)) != 0;
        }
        case FlagOp::Adc32: {
            const u32 src = static_cast<u32>(s);
            const u32 cf_in = static_cast<u32>(s >> 32);
            const u32 res = static_cast<u32>(r);
            const u32 a = res - src - cf_in;
            return ((a ^ res) & (src ^ res) & (u32(1) << 31)) != 0;
        }
        case FlagOp::Mul32:
            return static_cast<u32>(r) != 0;
        case FlagOp::Imul8: case FlagOp::Imul16:
        case FlagOp::Imul32: case FlagOp::Imul64:
        case FlagOp::Mul8: case FlagOp::Mul16: case FlagOp::Mul64:
            return try_cf();  // A multiply sets OF == CF.
        case FlagOp::Rol64_1: {
            const int cf = static_cast<int>(r & 1u);
            return static_cast<int>((r >> 63) & 1u) ^ cf;
        }
        case FlagOp::Ror64_1:
            return static_cast<int>(((r >> 63) ^ (r >> 62)) & 1u);
        default:
            // None; Shl64/Shr64/Sar64 (OF undefined above count 1, left as
            // it was); multi-bit Rol64/Ror64 (Intel leaves OF unchanged for a
            // rotate count other than 1).
            return -1;
        }
    }

    /// Evaluate x86 condition code `cc` (0x0..0xF) straight from the lazy
    /// state. Returns 0 or 1, or -1 when the caller must materialize instead.
    [[nodiscard]] int try_condition(u8 cc) const noexcept {
        if (flag_op == FlagOp::None) return -1;
        switch (cc & 0xF) {
        case 0x0: return try_of();                       // O
        case 0x1: { const int v = try_of(); return v < 0 ? -1 : (v ^ 1); }
        case 0x2: return try_cf();                       // B  (CF)
        case 0x3: { const int v = try_cf(); return v < 0 ? -1 : (v ^ 1); }
        case 0x4: case 0x5:                              // Z  / NZ
        case 0x8: case 0x9:                              // S  / NS
        case 0xA: case 0xB: {                            // P  / NP
            const u32 w = result_width();
            if (w == 0) return -1;
            const u64 res = result_bits(w);
            int v;
            if ((cc & 0xE) == 0x4)      v = static_cast<int>(res == 0);
            else if ((cc & 0xE) == 0x8) v = static_cast<int>((res >> (w - 1)) & 1u);
            else v = static_cast<int>(
                     __builtin_parity(static_cast<u8>(res)) == 0);
            return (cc & 1) ? (v ^ 1) : v;
        }
        case 0x6: case 0x7: {                            // BE / A  (CF | ZF)
            const u32 w = result_width();
            if (w == 0) return -1;
            const int cf = try_cf();
            if (cf < 0) return -1;
            const int v = cf | static_cast<int>(result_bits(w) == 0);
            return (cc & 1) ? (v ^ 1) : v;
        }
        default: {                                       // L/GE/LE/G
            const u32 w = result_width();
            if (w == 0) return -1;
            const int of = try_of();
            if (of < 0) return -1;
            const u64 res = result_bits(w);
            int v = static_cast<int>((res >> (w - 1)) & 1u) ^ of;   // SF != OF
            if ((cc & 0xF) >= 0xE) v |= static_cast<int>(res == 0); // LE adds ZF
            return (cc & 1) ? (v ^ 1) : v;
        }
        }
    }

private:
    template <typename T>
    static int of_add(T a, T b, T result) noexcept {
        constexpr T sign_bit = static_cast<T>(1) << (sizeof(T) * 8 - 1);
        return ((a ^ result) & (b ^ result) & sign_bit) != 0;
    }
    template <typename T>
    static int of_sub(T a, T b, T result) noexcept {
        constexpr T sign_bit = static_cast<T>(1) << (sizeof(T) * 8 - 1);
        return ((a ^ b) & (a ^ result) & sign_bit) != 0;
    }
};

} // namespace vitreo::cpu
