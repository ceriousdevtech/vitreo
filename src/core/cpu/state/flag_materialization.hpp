// SPDX-License-Identifier: LGPL-2.1-only
/// @file flag_materialization.hpp
/// @brief Apply an individual lazy arithmetic or shift flag record.

#pragma once

#include "flags.hpp"

namespace vitreo::cpu::detail {

template <auto flag_op>
[[gnu::always_inline]] inline void materialize_integer_flags(Flags& flags, u64 flag_src, u64 flag_dst) noexcept {
    using FlagOp = decltype(flag_op);
    const u32 src32 = static_cast<u32>(flag_src);
    const u32 dst32 = static_cast<u32>(flag_dst);
    switch (flag_op) {
    // --- ADD ---
    case FlagOp::Add8: {
        u8 b = static_cast<u8>(flag_src);
        u8 r = static_cast<u8>(flag_dst);
        u8 a = r - b;
        flags.update_flags_add(a, b, r);
        break;
    }
    case FlagOp::Add32: {
        u32 a = dst32 - src32;
        flags.update_flags_add(a, src32, dst32);
        break;
    }
    // --- SUB ---
    case FlagOp::Sub32: {
        u32 a = dst32 + src32;
        flags.update_flags_sub(a, src32, dst32);
        break;
    }
    // --- SBB (carry-in packed in upper 32 bits of flag_src) ---
    case FlagOp::Sbb8: {
        u8 src = static_cast<u8>(flag_src);
        u8 cf_in = static_cast<u8>(flag_src >> 32);
        u8 result = static_cast<u8>(flag_dst);
        u8 a = static_cast<u8>(result + src + cf_in);
        flags.update_zsp(result);
        flags.set_cf(static_cast<u16>(a) <
                     static_cast<u16>(src) + cf_in);
        constexpr u8 sign_bit = u8(1) << 7;
        flags.set_of(((a ^ src) & (a ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    case FlagOp::Sbb16: {
        u16 src = static_cast<u16>(flag_src);
        u16 cf_in = static_cast<u16>(flag_src >> 32);
        u16 result = static_cast<u16>(flag_dst);
        u16 a = static_cast<u16>(result + src + cf_in);
        flags.update_zsp(result);
        flags.set_cf(static_cast<u32>(a) <
                     static_cast<u32>(src) + cf_in);
        constexpr u16 sign_bit = u16(1) << 15;
        flags.set_of(((a ^ src) & (a ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    case FlagOp::Sbb32: {
        u32 src = static_cast<u32>(flag_src);
        u32 cf_in = static_cast<u32>(flag_src >> 32);
        u32 result = dst32;
        u32 a = result + src + cf_in; // reconstruct original dst
        flags.update_zsp(result);
        flags.set_cf(static_cast<u64>(a) < static_cast<u64>(src) + cf_in);
        constexpr u32 sign_bit = u32(1) << 31;
        flags.set_of(((a ^ src) & (a ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    // --- ADC (carry-in packed in upper 32 bits of flag_src) ---
    // Intel SDM Vol. 2A ADC: DEST := DEST + SRC + CF; OF uses SRC (not
    // SRC+CF). Adc8/Adc16 mirror Sbb8's packing for the PE32 JIT path.
    case FlagOp::Adc8: {
        u8 src = static_cast<u8>(flag_src);
        u8 cf_in = static_cast<u8>(flag_src >> 32);
        u8 result = static_cast<u8>(flag_dst);
        u8 a = static_cast<u8>(result - src - cf_in);
        flags.update_zsp(result);
        u16 wide = static_cast<u16>(a) + static_cast<u16>(src) + cf_in;
        flags.set_cf(wide > 0xFF);
        constexpr u8 sign_bit = u8(1) << 7;
        flags.set_of(((a ^ result) & (src ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    case FlagOp::Adc16: {
        u16 src = static_cast<u16>(flag_src);
        u16 cf_in = static_cast<u16>(flag_src >> 32);
        u16 result = static_cast<u16>(flag_dst);
        u16 a = static_cast<u16>(result - src - cf_in);
        flags.update_zsp(result);
        u32 wide = static_cast<u32>(a) + static_cast<u32>(src) + cf_in;
        flags.set_cf(wide > 0xFFFF);
        constexpr u16 sign_bit = u16(1) << 15;
        flags.set_of(((a ^ result) & (src ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    case FlagOp::Adc32: {
        u32 src = static_cast<u32>(flag_src);
        u32 cf_in = static_cast<u32>(flag_src >> 32);
        u32 result = dst32;
        u32 a = result - src - cf_in; // reconstruct original dst
        flags.update_zsp(result);
        u64 wide = static_cast<u64>(a) + static_cast<u64>(src) + cf_in;
        flags.set_cf(wide > 0xFFFFFFFFULL);
        constexpr u32 sign_bit = u32(1) << 31;
        flags.set_of(((a ^ result) & (src ^ result) & sign_bit) != 0);
        flags.set_af(((a ^ src ^ result) & 0x10) != 0);
        break;
    }
    // --- SUB 8-bit ---
    case FlagOp::Sub8: {
        u8 s = static_cast<u8>(flag_src);
        u8 r = static_cast<u8>(flag_dst);
        u8 a = r + s;
        flags.update_flags_sub(a, s, r);
        break;
    }
    // --- Logic ---
    case FlagOp::And8:
    case FlagOp::Or8:
    case FlagOp::Xor8:
        flags.update_flags_logic(static_cast<u8>(flag_dst));
        break;
    case FlagOp::And32:
    case FlagOp::Or32:
    case FlagOp::Xor32:
        flags.update_flags_logic(dst32);
        break;
    // --- INC (preserves CF) ---
    case FlagOp::Inc8: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        const u8 original = static_cast<u8>(flag_src);
        const u8 result = static_cast<u8>(flag_dst);
        flags.update_flags_add(original, static_cast<u8>(1), result);
        flags.set_cf(cf);
        break;
    }
    case FlagOp::Inc16: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        const u16 original = static_cast<u16>(flag_src);
        const u16 result = static_cast<u16>(flag_dst);
        flags.update_flags_add(original, static_cast<u16>(1), result);
        flags.set_cf(cf);
        break;
    }
    case FlagOp::Inc32: {
        bool cf = ((flag_src >> 32) & 1u) != 0;
        flags.update_flags_add(src32, static_cast<u32>(1), dst32);
        flags.set_cf(cf);
        break;
    }
    // --- DEC (preserves CF) ---
    case FlagOp::Dec8: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        const u8 original = static_cast<u8>(flag_src);
        const u8 result = static_cast<u8>(flag_dst);
        flags.update_flags_sub(original, static_cast<u8>(1), result);
        flags.set_cf(cf);
        break;
    }
    case FlagOp::Dec16: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        const u16 original = static_cast<u16>(flag_src);
        const u16 result = static_cast<u16>(flag_dst);
        flags.update_flags_sub(original, static_cast<u16>(1), result);
        flags.set_cf(cf);
        break;
    }
    case FlagOp::Dec32: {
        bool cf = ((flag_src >> 32) & 1u) != 0;
        flags.update_flags_sub(src32, static_cast<u32>(1), dst32);
        flags.set_cf(cf);
        break;
    }
    // --- NEG ---
    case FlagOp::Neg32:
        flags.update_flags_sub(static_cast<u32>(0), src32, dst32);
        break;
    // NEG is `0 - original`, at the operand's own width. These two had no
    // arm at all, so publishing one left the PREVIOUS definition's flags
    // live and claimed by this instruction.
    case FlagOp::Neg8:
        flags.update_flags_sub(static_cast<u8>(0), static_cast<u8>(flag_src),
                               static_cast<u8>(flag_dst));
        break;
    case FlagOp::Neg16:
        flags.update_flags_sub(static_cast<u16>(0), static_cast<u16>(flag_src),
                               static_cast<u16>(flag_dst));
        break;
    // --- ADD 16-bit ---
    case FlagOp::Add16: {
        u16 s = static_cast<u16>(flag_src);
        u16 r = static_cast<u16>(flag_dst);
        u16 a = r - s;
        flags.update_flags_add(a, s, r);
        break;
    }
    // --- SUB 16-bit ---
    case FlagOp::Sub16: {
        u16 s = static_cast<u16>(flag_src);
        u16 r = static_cast<u16>(flag_dst);
        u16 a = r + s;
        flags.update_flags_sub(a, s, r);
        break;
    }
    // --- Logic 16-bit ---
    case FlagOp::And16:
    case FlagOp::Or16:
    case FlagOp::Xor16:
        flags.update_flags_logic(static_cast<u16>(flag_dst));
        break;
    // --- ADD 64-bit ---
    case FlagOp::Add64: {
        u64 s = flag_src;
        u64 r = flag_dst;
        u64 a = r - s;
        // ZF/SF/PF on 64-bit result
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        // CF: unsigned overflow
        flags.set_cf(r < a);
        // OF: signed overflow
        constexpr u64 sign_bit = u64(1) << 63;
        flags.set_of((((a ^ r) & (s ^ r)) & sign_bit) != 0);
        // AF: bit 4 carry
        flags.set_af(((a ^ s ^ r) & 0x10) != 0);
        break;
    }
    // --- SUB 64-bit ---
    case FlagOp::Sub64: {
        u64 s = flag_src;
        u64 r = flag_dst;
        u64 a = r + s;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_cf(a < s);
        constexpr u64 sign_bit = u64(1) << 63;
        flags.set_of((((a ^ s) & (a ^ r)) & sign_bit) != 0);
        flags.set_af(((a ^ s ^ r) & 0x10) != 0);
        break;
    }
    // --- Logic 64-bit (AND/OR/XOR/TEST) ---
    case FlagOp::And64:
    case FlagOp::Or64:
    case FlagOp::Xor64: {
        u64 r = flag_dst;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_cf(false);
        flags.set_of(false);
        flags.set_af(false);
        break;
    }
    // --- INC 64-bit (preserves CF) ---
    case FlagOp::Inc64: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        u64 r = flag_dst;
        u64 a = r - 1;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        constexpr u64 sign_bit = u64(1) << 63;
        flags.set_of((((a ^ r) & (1ULL ^ r)) & sign_bit) != 0);
        flags.set_af(((a ^ 1 ^ r) & 0x10) != 0);
        flags.set_cf(cf);
        break;
    }
    // --- DEC 64-bit (preserves CF) ---
    case FlagOp::Dec64: {
        const bool cf = ((flag_src >> 32) & 1u) != 0;
        u64 r = flag_dst;
        u64 a = r + 1;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        constexpr u64 sign_bit = u64(1) << 63;
        flags.set_of((((a ^ 1) & (a ^ r)) & sign_bit) != 0);
        flags.set_af(((a ^ 1 ^ r) & 0x10) != 0);
        flags.set_cf(cf);
        break;
    }
    // --- NEG 64-bit ---
    case FlagOp::Neg64: {
        u64 s = flag_src;
        u64 r = flag_dst;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_cf(s != 0);
        constexpr u64 sign_bit = u64(1) << 63;
        flags.set_of(((0ULL ^ s) & (0ULL ^ r) & sign_bit) != 0);
        flags.set_af((s & 0x0F) != 0);
        break;
    }
    default: break;
    }
}

template <auto flag_op>
[[gnu::always_inline]] inline void materialize_shift_flags(Flags& flags, u64 flag_src, u64 flag_dst) noexcept {
    using FlagOp = decltype(flag_op);
    switch (flag_op) {
    // --- SHL ---
    // Convention: flag_src = original, flag_dst = (count << 32) | result
    case FlagOp::Shl32: {
        u32 original = static_cast<u32>(flag_src);
        u32 result = static_cast<u32>(flag_dst);
        u32 cnt = static_cast<u32>(flag_dst >> 32) & 31;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf((original >> (32 - cnt)) & 1);
        flags.set_of((((original >> 31) ^ (original >> 30)) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    // --- SHR ---
    case FlagOp::Shr32: {
        u32 original = static_cast<u32>(flag_src);
        u32 result = static_cast<u32>(flag_dst);
        u32 cnt = static_cast<u32>(flag_dst >> 32) & 31;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf((original >> (cnt - 1)) & 1);
        flags.set_of(((original >> 31) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    // --- SAR ---
    case FlagOp::Sar32: {
        u32 original = static_cast<u32>(flag_src);
        u32 result = static_cast<u32>(flag_dst);
        u32 cnt = static_cast<u32>(flag_dst >> 32) & 31;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf((original >> (cnt - 1)) & 1);
        flags.set_of(0);
        flags.set_af(false);
        break;
    }
    // --- SHR 16-bit ---
    // Convention shared with Shr32: flag_src = zero-extended original,
    // flag_dst = (count << 32) | zero-extended result.
    case FlagOp::Shr16: {
        const u16 original = static_cast<u16>(flag_src);
        const u16 result = static_cast<u16>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf(cnt <= 16u &&
                     ((original >> (cnt - 1u)) & 1u) != 0);
        flags.set_of(((original >> 15u) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    // --- SHL/SAR 16-bit ---
    // AF is architecturally UNDEFINED after a shift. These clear it, the
    // same deterministic choice Shl32/Sar32 make, because a lazy record
    // that left it alone could not preserve it anyway: only one record
    // survives, so a preceding logic op's AF is gone by materialization.
    // Tests must exclude AF when comparing a shift, not chase it.
    // Same convention as Shl32/Sar32. These forced CF to false and
    // ignored the count, which is not "approximate" -- it is a different
    // answer from the interpreter's for every shift that moves a set bit
    // out. The count is already packed by the publishers.
    case FlagOp::Shl16: {
        const u16 original = static_cast<u16>(flag_src);
        const u16 result = static_cast<u16>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        // Bit (width - cnt) leaves last. Past the operand width every bit
        // has already gone, so nothing is carried out.
        flags.set_cf(cnt <= 16u && ((original >> (16u - cnt)) & 1u) != 0);
        flags.set_of((((original >> 15u) ^ (original >> 14u)) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    case FlagOp::Sar16: {
        const u16 original = static_cast<u16>(flag_src);
        const u16 result = static_cast<u16>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        // Bit (cnt - 1) leaves last. Past the width SAR is replicating the
        // sign, so the carry settles on the sign bit.
        flags.set_cf(((original >> (cnt <= 16u ? cnt - 1u : 15u)) & 1u) != 0);
        flags.set_of(false);
        flags.set_af(false);
        break;
    }
    // --- SHR 8-bit ---
    // Convention shared with Shr16/Shr32: flag_src = zero-extended
    // original, flag_dst = (count << 32) | zero-extended result.
    case FlagOp::Shr8: {
        const u8 original = static_cast<u8>(flag_src);
        const u8 result = static_cast<u8>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf(cnt <= 8u &&
                     ((original >> (cnt - 1u)) & 1u) != 0);
        flags.set_of(((original >> 7u) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    // --- SHL/SAR 8-bit --- (see the 16-bit pair above)
    case FlagOp::Shl8: {
        const u8 original = static_cast<u8>(flag_src);
        const u8 result = static_cast<u8>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf(cnt <= 8u && ((original >> (8u - cnt)) & 1u) != 0);
        flags.set_of((((original >> 7u) ^ (original >> 6u)) & 1u) != 0);
        flags.set_af(false);
        break;
    }
    case FlagOp::Sar8: {
        const u8 original = static_cast<u8>(flag_src);
        const u8 result = static_cast<u8>(flag_dst);
        const u32 cnt = static_cast<u32>(flag_dst >> 32) & 31u;
        if (cnt == 0) break;
        flags.update_zsp(result);
        flags.set_cf(((original >> (cnt <= 8u ? cnt - 1u : 7u)) & 1u) != 0);
        flags.set_of(false);
        flags.set_af(false);
        break;
    }
    // ====================================================================
    // 64-bit variants (used by 64-bit JIT)
    // ====================================================================
    // --- SHL/SHR/SAR 64-bit, masked count 2..63 ---
    // Convention: flag_src = original, flag_dst = result, both full 64-bit,
    // so there is no room for the count, and this record alone does not
    // determine CF. That is a contract between the publishers and this
    // case, not an approximation (Intel SDM Vol. 2 SAL/SAR/SHL/SHR):
    //   * ZF/SF/PF follow the result, and are set here.
    //   * CF, the last bit shifted out, is written by every publisher of
    //     these three records into rflags.CF and cf_overlay
    //     (JitCompiler::emit_shift64_cf / emit_shift64_cf_imm; the IR's
    //     SetCf), so it is left alone here.
    //   * OF is defined only for a count of 1, which publishes the
    //     Shl64_1 / Shr64_1 / Sar64_1 records instead -- the CL forms
    //     switch at run time. Above 1 OF is undefined; Intel processors
    //     give it the count-of-1 value for the original operand, which
    //     flag_src holds.
    //   * AF is undefined after a shift and is cleared, the same
    //     deterministic choice every narrower shift record makes.
    //   * A zero count publishes nothing (it changes no flag).
    // try_cf()/try_of() return -1 for these records for the same reason.
    case FlagOp::Shl64:
    case FlagOp::Shr64:
    case FlagOp::Sar64: {
        u64 r = flag_dst;
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_af(false);
        // flag_src = the original operand (every publisher records it).
        if (flag_op == FlagOp::Shl64)
            flags.set_of((((flag_src >> 63) ^ (flag_src >> 62)) & 1u) != 0);
        else if (flag_op == FlagOp::Shr64)
            flags.set_of(((flag_src >> 63) & 1u) != 0);
        else
            flags.set_of(false);
        break;
    }
    // --- By-1 shift variants: CF/OF are fully defined for count == 1 ---
    // Convention: flag_src = original value, flag_dst = result.
    case FlagOp::Shl64_1: {
        u64 orig = flag_src;
        u64 r    = flag_dst;
        bool cf = (orig >> 63) != 0;          // last bit shifted out (bit 63)
        bool of = cf ^ ((r >> 63) != 0);       // OF = sign change
        flags.set_cf(cf);
        flags.set_of(of);
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_af(false);
        break;
    }
    case FlagOp::Shr64_1: {
        u64 orig = flag_src;
        u64 r    = flag_dst;
        bool cf = (orig & 1) != 0;             // last bit shifted out (bit 0)
        bool of = (orig >> 63) != 0;            // OF = original sign bit (sign changed to 0)
        flags.set_cf(cf);
        flags.set_of(of);
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_af(false);
        break;
    }
    case FlagOp::Sar64_1: {
        u64 orig = flag_src;
        u64 r    = flag_dst;
        bool cf = (orig & 1) != 0;             // last bit shifted out (bit 0)
        flags.set_cf(cf);
        flags.set_of(false);                   // SAR by 1 never sets OF
        flags.set_zf(r == 0);
        flags.set_sf((r >> 63) & 1);
        flags.set_pf(__builtin_parity(static_cast<u8>(r)) == 0);
        flags.set_af(false);
        break;
    }
    // --- ROL/ROR 64-bit ---
    // Intel: ROL/ROR only define CF; OF is defined only when count == 1.
    // ZF/SF/PF/AF are untouched. flag_dst = result.
    case FlagOp::Rol64: {
        // CF = LSB of result.
        flags.set_cf((flag_dst & 1) != 0);
        break;
    }
    case FlagOp::Rol64_1: {
        // CF = result bit 0; OF = MSB(result) XOR CF.
        u64 r = flag_dst;
        bool cf = (r & 1) != 0;
        bool msb = (r >> 63) & 1;
        flags.set_cf(cf);
        flags.set_of(msb ^ cf);
        break;
    }
    case FlagOp::Ror64: {
        // CF = MSB of result.
        flags.set_cf(((flag_dst >> 63) & 1) != 0);
        break;
    }
    case FlagOp::Ror64_1: {
        // CF = MSB(result); OF = MSB XOR (MSB-1) of result.
        u64 r = flag_dst;
        bool msb   = (r >> 63) & 1;
        bool msb_1 = (r >> 62) & 1;
        flags.set_cf(msb);
        flags.set_of(msb ^ msb_1);
        break;
    }
    default: break;
    }
}

} // namespace vitreo::cpu::detail
