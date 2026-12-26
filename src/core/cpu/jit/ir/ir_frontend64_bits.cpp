// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_bits.cpp
/// @brief Long-mode bit instructions: BT/BTS/BTR/BTC, BSF/BSR,
///        LZCNT/TZCNT/POPCNT, BSWAP and the flagless BMI2 shifts.
///
/// Semantics: Intel SDM Vol. 2A-2D. The flags those pages leave undefined are
/// the ones Intel processors produce (tools/oracle_probe/
/// scalar_insn_checksum_probe --all-flags), as in the interpreter.

#include "ir_frontend64_rm.hpp"

namespace vitreo::cpu::jit::ir {

namespace {

// ---- BT / BTS / BTR / BTC ----

enum class BitAction : u8 { Test, Set, Reset, Complement };

struct BitTest {
    BitAction action{BitAction::Test};
    Type width{Type::Void};
};

[[nodiscard]] BitTest bit_test_form(Opcode op) noexcept {
    switch (op) {
#define VITREO_BIT_FORMS(NAME, ACTION)                                                     \
    case Opcode::NAME##_RM16_R16: case Opcode::NAME##_RM16_IMM8: return {ACTION, Type::I16}; \
    case Opcode::NAME##_RM32_R32: case Opcode::NAME##_RM32_IMM8: return {ACTION, Type::I32}; \
    case Opcode::NAME##_RM64_R64: case Opcode::NAME##_RM64_IMM8: return {ACTION, Type::I64};
    VITREO_BIT_FORMS(BT, BitAction::Test)
    VITREO_BIT_FORMS(BTS, BitAction::Set)
    VITREO_BIT_FORMS(BTR, BitAction::Reset)
    VITREO_BIT_FORMS(BTC, BitAction::Complement)
#undef VITREO_BIT_FORMS
    default: return {};
    }
}

[[nodiscard]] FamilyVerdict try_bit_test(IrBuilder& b, const DecodedInstruction& insn,
                                         u64 next_rip) {
    const BitTest form = bit_test_form(insn.opcode);
    if (form.width == Type::Void) return std::nullopt;
    const auto& px = insn.prefixes;
    if (px.rep || px.repne || px.vex || px.evex)
        return InsnVerdict{false, DeclineReason::UnsupportedPrefix};
    const InsnVerdict declined{false, DeclineReason::UnsupportedOperand};
    if (insn.operand_count < 2) return declined;

    const Type w = form.width;
    const u32 bits = static_cast<u32>(type_bits(w));
    const auto& base = insn.operands[0];
    const auto& offset = insn.operands[1];
    const bool in_memory = base.type == mem_operand_type(w);
    const bool by_register = is_gpr_operand(offset, w);
    if (!in_memory && !is_gpr_operand(base, w)) return declined;
    if (!by_register && !is_immediate_operand(offset.type)) return declined;
    // LOCK needs a memory operand that is written; the rest is #UD.
    if (px.lock && (!in_memory || form.action == BitAction::Test)) return declined;

    const u32 imm = static_cast<u32>(offset.imm) & 0xFFu;
    ValueId address = kInvalidValue;
    if (in_memory) {
        // An immediate past the operand names a bit the manual leaves to the
        // assembler (Intel SDM Vol. 2A BT): processors reduce it, the
        // interpreter addresses the bit string.
        if (!by_register && imm >= bits) return declined;
        // A register offset's bit string wraps at 4 GB under 67h.
        if (by_register && px.address_size) return declined;
        address = rm_address(b, insn, base, w, next_rip);
        if (address == kInvalidValue) return declined;
    }

    // The offset modulo the width, at the width the shifts below use.
    const Type work = w == Type::I64 ? Type::I64 : Type::I32;
    ValueId index = kInvalidValue;
    if (by_register) {
        const ValueId raw = b.gpr_read(gpr_operand(insn, offset, w));
        if (in_memory) {
            // The register offset is signed and selects the operand-sized unit
            // that holds the bit: EA + (size * (offset DIV bits)).
            const ValueId wide = w == Type::I64 ? raw : b.sext(Type::I64, raw);
            const u32 log2_bits = w == Type::I16 ? 4u : w == Type::I32 ? 5u : 6u;
            address = b.lea(Type::I64, address,
                            b.shift_imm(Op::Sar, Type::I64, wide, log2_bits),
                            bits / 8, 0);
        }
        index = w == Type::I16
            ? b.binary(Op::And, work, b.zext(work, raw), b.constant(work, 15)) : raw;
    }

    const auto mask = [&](bool inverted) {
        if (!by_register) {
            const u64 bit = u64{1} << (imm % bits);
            return constant_of(b, work, inverted ? ~bit : bit);
        }
        const ValueId bit = b.shift_reg(Op::Shl, work, b.constant(work, 1), index);
        return inverted ? b.unary(Op::Not, work, bit) : bit;
    };

    ValueId original = kInvalidValue;
    ValueId updated = kInvalidValue;
    if (px.lock) {
        const AtomicKind kind = form.action == BitAction::Set   ? AtomicKind::Set
                              : form.action == BitAction::Reset ? AtomicKind::Clr
                                                                : AtomicKind::Eor;
        const ValueId bit = mask(false);
        original = at_least_word(
            b, b.atomic_rmw(kind, address, w == Type::I16 ? b.trunc(w, bit) : bit,
                            kMemFaultState), w);
    } else {
        original = at_least_word(b, in_memory ? b.load(w, address, kMemFaultState)
                                              : b.gpr_read(gpr_operand(insn, base, w)), w);
        switch (form.action) {
        case BitAction::Test: break;
        case BitAction::Set: updated = b.binary(Op::Or, work, original, mask(false)); break;
        case BitAction::Reset: updated = b.binary(Op::And, work, original, mask(true)); break;
        case BitAction::Complement: updated = b.binary(Op::Xor, work, original, mask(false)); break;
        }
        if (updated != kInvalidValue && w == Type::I16) updated = b.trunc(w, updated);
        if (updated != kInvalidValue && in_memory)
            b.store(w, address, updated, kMemFaultState);
    }

    // CF is the bit as it was; every other flag keeps its value.
    const ValueId selected = by_register
        ? b.shift_reg(Op::Shr, work, original, index)
        : imm % bits == 0 ? original
                          : b.shift_imm(Op::Shr, work, original, imm % bits);
    b.set_flag_overlay(Op::SetCf, selected, work);
    if (updated != kInvalidValue && !in_memory)
        b.gpr_write(gpr_operand(insn, base, w), updated);
    return InsnVerdict{true, DeclineReason::None};
}

// ---- BSF / BSR / LZCNT / TZCNT / POPCNT ----

enum class Count : u8 { ScanForward, ScanReverse, Leading, Trailing, Ones };

struct CountForm {
    Count count{Count::ScanForward};
    Type width{Type::Void};
};

[[nodiscard]] CountForm count_form(Opcode op) noexcept {
    switch (op) {
#define VITREO_COUNT_FORMS(NAME, COUNT)                          \
    case Opcode::NAME##_R16_RM16: return {COUNT, Type::I16};     \
    case Opcode::NAME##_R32_RM32: return {COUNT, Type::I32};     \
    case Opcode::NAME##_R64_RM64: return {COUNT, Type::I64};
    VITREO_COUNT_FORMS(BSF, Count::ScanForward)
    VITREO_COUNT_FORMS(BSR, Count::ScanReverse)
    VITREO_COUNT_FORMS(LZCNT, Count::Leading)
    VITREO_COUNT_FORMS(TZCNT, Count::Trailing)
    VITREO_COUNT_FORMS(POPCNT, Count::Ones)
#undef VITREO_COUNT_FORMS
    default: return {};
    }
}

/// Write a count (an I64 no larger than 64) to the destination register. A
/// 32-bit destination zero-extends, which the I64 write already is.
void write_count(IrBuilder& b, const DecodedInstruction& insn, const X86Operand& dst,
                 Type w, ValueId count) {
    if (w == Type::I16) b.gpr_write(gpr_operand(insn, dst, w), b.trunc(w, count));
    else b.gpr_write(GuestReg{static_cast<u8>(dst.reg), Type::I64}, count);
}

[[nodiscard]] FamilyVerdict try_bit_count(IrBuilder& b, const DecodedInstruction& insn,
                                          u64 next_rip, ValueId& live_flags) {
    const CountForm form = count_form(insn.opcode);
    if (form.width == Type::Void) return std::nullopt;
    const auto& px = insn.prefixes;
    const bool scan = form.count == Count::ScanForward || form.count == Count::ScanReverse;
    // F3 is the mandatory prefix of the three counts.
    if (px.lock || px.repne || px.vex || px.evex || (scan && px.rep))
        return InsnVerdict{false, DeclineReason::UnsupportedPrefix};
    const InsnVerdict declined{false, DeclineReason::UnsupportedOperand};
    const Type w = form.width;
    if (insn.operand_count < 2 || !is_gpr_operand(insn.operands[0], w)) return declined;
    const auto& dst = insn.operands[0];
    const ValueId read = read_rm(b, insn, insn.operands[1], w, next_rip);
    if (read == kInvalidValue) return declined;
    const ValueId src = at_least_word(b, read, w);
    const u64 host_bits = w == Type::I64 ? 64 : 32;
    const auto wide_constant = [&](u64 v) { return b.constant(Type::I64, v); };

    if (scan) {
        const ValueId index = form.count == Count::ScanForward
            ? b.count_bits(Op::Ctz, Type::I64, src)
            : b.binary(Op::Xor, Type::I64, b.count_bits(Op::Clz, Type::I64, src),
                       wide_constant(host_bits - 1));
        // A zero source leaves the destination, all 64 bits of it, alone.
        const ValueId kept = b.gpr_read(GuestReg{static_cast<u8>(dst.reg), Type::I64});
        const ValueId result = b.select(Type::I64, src, index, kept);
        // ZF = source is zero, PF = the parity of the index (set for a zero
        // source), the rest clear: a logic record over the index with a bit
        // above its low byte set, or over zero.
        const ValueId seen = b.select(
            Type::I64, src,
            b.binary(Op::Or, Type::I64, index, wide_constant(u64{1} << 32)),
            wide_constant(0));
        live_flags = b.def_flags(flag_record(FlagOp::And64), seen,
                                 b.binary(Op::And, Type::I64, seen, seen));
        write_count(b, insn, dst, w, result);
        return InsnVerdict{true, DeclineReason::None};
    }

    ValueId count = kInvalidValue;
    switch (form.count) {
    case Count::Leading:
        count = b.count_bits(Op::Clz, Type::I64, src);
        if (w == Type::I16) count = b.binary(Op::Sub, Type::I64, count, wide_constant(16));
        break;
    case Count::Trailing:
        count = b.count_bits(Op::Ctz, Type::I64,
            w == Type::I16 ? b.binary(Op::Or, Type::I32, src, b.constant(Type::I32, 0x10000))
                           : src);
        break;
    default:
        count = b.count_bits(Op::Popcnt, Type::I64, src);
        break;
    }
    // ZF = result is zero, whose leading-zero count, 64, is ZF's own bit. For
    // LZCNT and TZCNT, CF = source is zero, which is when the count reaches
    // the width. The rest are clear.
    static_assert(FLAG_CF == 1u && FLAG_ZF == 64u);
    ValueId image = b.binary(Op::And, Type::I64, b.count_bits(Op::Clz, Type::I64, count),
                             wide_constant(FLAG_ZF));
    if (form.count != Count::Ones) {
        const u32 log2_bits = w == Type::I16 ? 4u : w == Type::I32 ? 5u : 6u;
        image = b.binary(Op::Or, Type::I64, image,
                         b.shift_imm(Op::Shr, Type::I64, count, log2_bits));
    }
    live_flags = b.def_flags_image(image);
    write_count(b, insn, dst, w, count);
    return InsnVerdict{true, DeclineReason::None};
}

// ---- BSWAP ----

[[nodiscard]] FamilyVerdict try_bswap(IrBuilder& b, const DecodedInstruction& insn) {
    const Type w = insn.opcode == Opcode::BSWAP_R32   ? Type::I32
                 : insn.opcode == Opcode::BSWAP_R64   ? Type::I64
                                                      : Type::Void;
    if (w == Type::Void) return std::nullopt;
    const auto& px = insn.prefixes;
    if (px.lock || px.rep || px.repne || px.vex || px.evex)
        return InsnVerdict{false, DeclineReason::UnsupportedPrefix};
    if (insn.operand_count < 1 || !is_gpr_operand(insn.operands[0], w))
        return InsnVerdict{false, DeclineReason::UnsupportedOperand};
    const GuestReg reg = gpr_operand(insn, insn.operands[0], w);
    b.gpr_write(reg, b.unary(Op::Bswap, w, b.gpr_read(reg)));
    return InsnVerdict{true, DeclineReason::None};
}

// ---- SHLX / SHRX / SARX / RORX ----

[[nodiscard]] FamilyVerdict try_bmi2_shift(IrBuilder& b, const DecodedInstruction& insn,
                                           u64 next_rip) {
    struct Form { Op op; Type width; };
    Form form{Op::Shl, Type::Void};
    switch (insn.opcode) {
    case Opcode::SHLX_R32_RM32_R32: form = {Op::Shl, Type::I32}; break;
    case Opcode::SHLX_R64_RM64_R64: form = {Op::Shl, Type::I64}; break;
    case Opcode::SHRX_R32_RM32_R32: form = {Op::Shr, Type::I32}; break;
    case Opcode::SHRX_R64_RM64_R64: form = {Op::Shr, Type::I64}; break;
    case Opcode::SARX_R32_RM32_R32: form = {Op::Sar, Type::I32}; break;
    case Opcode::SARX_R64_RM64_R64: form = {Op::Sar, Type::I64}; break;
    case Opcode::RORX_R32_RM32_IMM8: form = {Op::Ror, Type::I32}; break;
    case Opcode::RORX_R64_RM64_IMM8: form = {Op::Ror, Type::I64}; break;
    default: return std::nullopt;
    }
    const auto& px = insn.prefixes;
    if (px.lock || px.evex)
        return InsnVerdict{false, DeclineReason::UnsupportedPrefix};
    const InsnVerdict declined{false, DeclineReason::UnsupportedOperand};
    const Type w = form.width;
    const u32 bits = static_cast<u32>(type_bits(w));
    const bool rotate = form.op == Op::Ror;
    if (insn.operand_count < (rotate ? 3u : 2u) || !is_gpr_operand(insn.operands[0], w))
        return declined;
    if (rotate && !is_immediate_operand(insn.operands[2].type)) return declined;
    if (!rotate && px.vex_vvvv > 15) return declined;
    const ValueId src = read_rm(b, insn, insn.operands[1], w, next_rip);
    if (src == kInvalidValue) return declined;
    ValueId result = kInvalidValue;
    if (rotate) {
        const u32 n = static_cast<u32>(insn.operands[2].imm) & (bits - 1);
        result = n == 0 ? src : b.shift_imm(Op::Ror, w, src, n);
    } else {
        // VEX.vvvv is the count register; only its low five or six bits count.
        result = b.shift_reg(form.op, w, src, b.gpr_read(GuestReg{px.vex_vvvv, w}));
    }
    b.gpr_write(gpr_operand(insn, insn.operands[0], w), result);
    return InsnVerdict{true, DeclineReason::None};
}

}  // namespace

FamilyVerdict try_long_mode_bits(IrBuilder& builder, const DecodedInstruction& insn,
                                 u64 next_rip, ValueId& live_flags) {
    if (const auto v = try_bit_test(builder, insn, next_rip)) return v;
    if (const auto v = try_bit_count(builder, insn, next_rip, live_flags)) return v;
    if (const auto v = try_bswap(builder, insn)) return v;
    return try_bmi2_shift(builder, insn, next_rip);
}

}  // namespace vitreo::cpu::jit::ir
