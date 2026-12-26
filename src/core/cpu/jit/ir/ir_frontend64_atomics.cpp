// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend64_atomics.cpp
/// @brief Long-mode exchanges (XCHG, XADD, CMPXCHG) and the LOCKed forms of
///        ADD/SUB/AND/OR/XOR/INC/DEC/NOT.
///
/// A locked instruction's memory access is one `AtomicRmw`; its result and
/// flags are then recomputed from the value that returns. The access comes
/// first, so a fault commits nothing, and the registers are written last, so
/// a source still reads its value from before the instruction.

#include "ir_frontend64_rm.hpp"

namespace vitreo::cpu::jit::ir {

namespace {

constexpr RecordFamily kAddRecords{FlagOp::Add8, FlagOp::Add16, FlagOp::Add32, FlagOp::Add64};
constexpr RecordFamily kSubRecords{FlagOp::Sub8, FlagOp::Sub16, FlagOp::Sub32, FlagOp::Sub64};
constexpr RecordFamily kAndRecords{FlagOp::And8, FlagOp::And16, FlagOp::And32, FlagOp::And64};
constexpr RecordFamily kOrRecords{FlagOp::Or8, FlagOp::Or16, FlagOp::Or32, FlagOp::Or64};
constexpr RecordFamily kXorRecords{FlagOp::Xor8, FlagOp::Xor16, FlagOp::Xor32, FlagOp::Xor64};
constexpr RecordFamily kIncRecords{FlagOp::Inc8, FlagOp::Inc16, FlagOp::Inc32, FlagOp::Inc64};
constexpr RecordFamily kDecRecords{FlagOp::Dec8, FlagOp::Dec16, FlagOp::Dec32, FlagOp::Dec64};

constexpr InsnVerdict kBuilt{true, DeclineReason::None};
constexpr InsnVerdict kOperandDeclined{false, DeclineReason::UnsupportedOperand};
constexpr InsnVerdict kPrefixDeclined{false, DeclineReason::UnsupportedPrefix};

/// REP/REPNE on a locked instruction are the HLE hints, which processors
/// without HLE ignore; they are too rare to be worth admitting.
[[nodiscard]] bool foreign_prefix(const DecodedInstruction& insn) noexcept {
    const auto& px = insn.prefixes;
    return px.rep || px.repne || px.vex || px.evex;
}

// ---- LOCK ADD / SUB / AND / OR / XOR / INC / DEC / NOT ----

struct LockedAlu {
    enum class Kind : u8 { None, Add, Sub, And, Or, Xor, Inc, Dec, Not };
    Kind kind{Kind::None};
    Type width{Type::Void};
};

[[nodiscard]] LockedAlu locked_alu_form(Opcode op) noexcept {
    using K = LockedAlu::Kind;
    switch (op) {
#define VITREO_LOCKED_ALU(NAME)                                                    \
    case Opcode::NAME##_RM8_R8: case Opcode::NAME##_RM8_IMM8:                       \
        return {VITREO_LOCKED_KIND, Type::I8};                                     \
    case Opcode::NAME##_RM16_R16: case Opcode::NAME##_RM16_IMM16:                   \
    case Opcode::NAME##_RM16_IMM8:                                                 \
        return {VITREO_LOCKED_KIND, Type::I16};                                    \
    case Opcode::NAME##_RM32_R32: case Opcode::NAME##_RM32_IMM32:                   \
    case Opcode::NAME##_RM32_IMM8:                                                 \
        return {VITREO_LOCKED_KIND, Type::I32};                                    \
    case Opcode::NAME##_RM64_R64: case Opcode::NAME##_RM64_IMM32:                   \
    case Opcode::NAME##_RM64_IMM8:                                                 \
        return {VITREO_LOCKED_KIND, Type::I64};
#define VITREO_LOCKED_KIND K::Add
    VITREO_LOCKED_ALU(ADD)
#undef VITREO_LOCKED_KIND
#define VITREO_LOCKED_KIND K::Sub
    VITREO_LOCKED_ALU(SUB)
#undef VITREO_LOCKED_KIND
#define VITREO_LOCKED_KIND K::And
    VITREO_LOCKED_ALU(AND)
#undef VITREO_LOCKED_KIND
#define VITREO_LOCKED_KIND K::Or
    VITREO_LOCKED_ALU(OR)
#undef VITREO_LOCKED_KIND
#define VITREO_LOCKED_KIND K::Xor
    VITREO_LOCKED_ALU(XOR)
#undef VITREO_LOCKED_KIND
#undef VITREO_LOCKED_ALU
    case Opcode::INC_RM8:  return {K::Inc, Type::I8};
    case Opcode::INC_RM16: return {K::Inc, Type::I16};
    case Opcode::INC_RM32: return {K::Inc, Type::I32};
    case Opcode::INC_RM64: return {K::Inc, Type::I64};
    case Opcode::DEC_RM8:  return {K::Dec, Type::I8};
    case Opcode::DEC_RM16: return {K::Dec, Type::I16};
    case Opcode::DEC_RM32: return {K::Dec, Type::I32};
    case Opcode::DEC_RM64: return {K::Dec, Type::I64};
    case Opcode::NOT_RM8:  return {K::Not, Type::I8};
    case Opcode::NOT_RM16: return {K::Not, Type::I16};
    case Opcode::NOT_RM32: return {K::Not, Type::I32};
    case Opcode::NOT_RM64: return {K::Not, Type::I64};
    default: return {};
    }
}

[[nodiscard]] FamilyVerdict try_locked_alu(IrBuilder& b, const DecodedInstruction& insn,
                                           u64 next_rip, ValueId& live_flags) {
    using K = LockedAlu::Kind;
    if (!insn.prefixes.lock) return std::nullopt;
    const LockedAlu form = locked_alu_form(insn.opcode);
    if (form.kind == K::None) return std::nullopt;
    if (foreign_prefix(insn)) return kPrefixDeclined;
    const Type w = form.width;
    const bool unary = form.kind == K::Inc || form.kind == K::Dec || form.kind == K::Not;
    // A register destination under LOCK is #UD.
    if (insn.operand_count < (unary ? 1u : 2u) ||
        insn.operands[0].type != mem_operand_type(w)) return kOperandDeclined;

    // The second operand, and the value the atomic combines with memory.
    ValueId value = kInvalidValue;
    bool immediate = true;
    u64 bits = 0;
    if (form.kind == K::Inc) {
        bits = 1;
    } else if (form.kind == K::Dec || form.kind == K::Not) {
        bits = ~u64{0};
    } else if (const auto& src = insn.operands[1]; is_immediate_operand(src.type)) {
        // Immediates sign-extend to the operand width.
        bits = src.type == OperandType::Imm8
                   ? static_cast<u64>(static_cast<i64>(static_cast<i8>(src.imm)))
             : src.type == OperandType::Imm32
                   ? static_cast<u64>(static_cast<i64>(static_cast<i32>(src.imm)))
                   : static_cast<u64>(src.imm);
    } else if (is_gpr_operand(src, w)) {
        immediate = false;
        value = b.gpr_read(gpr_operand(insn, src, w));
    } else {
        return kOperandDeclined;
    }
    const ValueId address = rm_address(b, insn, insn.operands[0], w, next_rip);
    if (address == kInvalidValue) return kOperandDeclined;
    const bool merges = form.kind == K::Inc || form.kind == K::Dec;
    const ValueId inherited = merges ? require_flags(b, live_flags) : kInvalidValue;
    if (immediate) value = constant_of(b, w, bits);

    AtomicKind atomic = AtomicKind::Add;
    ValueId operand = value;
    if (form.kind == K::Sub) {
        operand = immediate ? constant_of(b, w, u64{0} - bits) : b.unary(Op::Neg, w, value);
    } else if (form.kind == K::And) {
        atomic = AtomicKind::Clr;
        operand = immediate ? constant_of(b, w, ~bits) : b.unary(Op::Not, w, value);
    } else if (form.kind == K::Or) {
        atomic = AtomicKind::Set;
    } else if (form.kind == K::Xor || form.kind == K::Not) {
        atomic = AtomicKind::Eor;
    }
    const ValueId old = b.atomic_rmw(atomic, address, operand, kMemFaultState);
    if (form.kind == K::Not) return kBuilt;
    if (merges) {
        // INC's and DEC's records take the original value and CF as it was.
        const bool inc = form.kind == K::Inc;
        const ValueId result = b.binary(inc ? Op::Add : Op::Sub, w, old, b.constant(w, 1));
        live_flags = b.def_flags(flag_record((inc ? kIncRecords : kDecRecords).at(w)),
                                 old, result, inherited);
        return kBuilt;
    }
    struct Rule { Op op; const RecordFamily* records; };
    const Rule rule = form.kind == K::Add ? Rule{Op::Add, &kAddRecords}
                    : form.kind == K::Sub ? Rule{Op::Sub, &kSubRecords}
                    : form.kind == K::And ? Rule{Op::And, &kAndRecords}
                    : form.kind == K::Or  ? Rule{Op::Or, &kOrRecords}
                                          : Rule{Op::Xor, &kXorRecords};
    live_flags = b.def_flags(flag_record(rule.records->at(w)), value,
                             b.binary(rule.op, w, old, value));
    return kBuilt;
}

// ---- CMPXCHG ----

[[nodiscard]] Type cmpxchg_width(Opcode op) noexcept {
    switch (op) {
    case Opcode::CMPXCHG_RM8_R8: return Type::I8;
    case Opcode::CMPXCHG_RM16_R16: return Type::I16;
    case Opcode::CMPXCHG_RM32_R32: return Type::I32;
    case Opcode::CMPXCHG_RM64_R64: return Type::I64;
    default: return Type::Void;
    }
}

[[nodiscard]] FamilyVerdict try_cmpxchg(IrBuilder& b, const DecodedInstruction& insn,
                                        u64 next_rip, ValueId& live_flags) {
    const Type w = cmpxchg_width(insn.opcode);
    if (w == Type::Void) return std::nullopt;
    if (foreign_prefix(insn)) return kPrefixDeclined;
    if (insn.operand_count < 2 || !is_gpr_operand(insn.operands[1], w))
        return kOperandDeclined;
    const auto& dst = insn.operands[0];
    const bool in_memory = dst.type == mem_operand_type(w);
    if (!in_memory && (insn.prefixes.lock || !is_gpr_operand(dst, w)))
        return kOperandDeclined;
    const GuestReg acc_reg{0, w};
    const bool narrow = w == Type::I8 || w == Type::I16;

    // The flags are `accumulator - DEST`'s, measured on silicon
    // (tools/oracle_probe/cmpxchg_flag_probe.c): that record's ZF is the
    // equality the instruction reports.
    ValueId address = kInvalidValue;
    if (in_memory) {
        address = rm_address(b, insn, dst, w, next_rip);
        if (address == kInvalidValue) return kOperandDeclined;
    }
    const ValueId source = b.gpr_read(gpr_operand(insn, insn.operands[1], w));
    const ValueId acc = b.gpr_read(acc_reg);
    // The destination is written either way (Intel SDM Vol. 2A CMPXCHG), so
    // even an unequal compare needs it writable: the atomic for the unlocked
    // form too, which may be stronger than the instruction but not weaker.
    const ValueId old = in_memory
        ? b.atomic_rmw(AtomicKind::Cas, address, source, kMemFaultState, acc)
        : b.gpr_read(gpr_operand(insn, dst, w));
    const ValueId difference = b.binary(Op::Sub, w, acc, old);
    live_flags = b.def_flags(flag_record(kSubRecords.at(w)), old, difference);

    // On a match the accumulator already equals the old value, so writing it
    // always is right except at 32 bits, where a match leaves RAX[63:32].
    const GuestReg rax{0, Type::I64};
    ValueId equal = kInvalidValue;
    if (!narrow && (w == Type::I32 || !in_memory)) equal = b.eval_cc(live_flags, 0x4);
    if (in_memory) {
        if (w == Type::I32)
            b.gpr_write(rax, b.select(Type::I64, equal, b.gpr_read(rax),
                                      b.zext(Type::I64, old)));
        else
            b.gpr_write(acc_reg, old);
        return kBuilt;
    }
    // Register destination: the accumulator first and the destination last,
    // which `cmpxchg eax, ecx` observes. A failed compare leaves the
    // destination alone, its bits 63:32 included.
    if (narrow) {
        const ValueId differs = b.zext(Type::I64, difference);
        const ValueId stored = b.trunc(w, b.select(Type::I64, differs,
                                                   b.zext(Type::I64, old),
                                                   b.zext(Type::I64, source)));
        b.gpr_write(acc_reg, old);
        b.gpr_write(gpr_operand(insn, dst, w), stored);
        return kBuilt;
    }
    const GuestReg wide_dst{static_cast<u8>(dst.reg), Type::I64};
    const auto widened = [&](ValueId v) {
        return w == Type::I32 ? b.zext(Type::I64, v) : v;
    };
    const ValueId stored = b.select(Type::I64, equal, widened(source), b.gpr_read(wide_dst));
    const ValueId loaded = b.select(Type::I64, equal, b.gpr_read(rax), widened(old));
    b.gpr_write(rax, loaded);
    b.gpr_write(wide_dst, stored);
    return kBuilt;
}

// ---- XCHG / XADD ----

struct Exchange {
    bool add{false};
    Type width{Type::Void};
};

[[nodiscard]] Exchange exchange_form(Opcode op) noexcept {
    switch (op) {
    case Opcode::XCHG_AX_R16:   return {false, Type::I16};
    case Opcode::XCHG_EAX_R32:  return {false, Type::I32};
    case Opcode::XCHG_RAX_R64:  return {false, Type::I64};
    case Opcode::XCHG_RM8_R8:   return {false, Type::I8};
    case Opcode::XCHG_RM16_R16: return {false, Type::I16};
    case Opcode::XCHG_RM32_R32: return {false, Type::I32};
    case Opcode::XCHG_RM64_R64: return {false, Type::I64};
    case Opcode::XADD_RM8_R8:   return {true, Type::I8};
    case Opcode::XADD_RM16_R16: return {true, Type::I16};
    case Opcode::XADD_RM32_R32: return {true, Type::I32};
    case Opcode::XADD_RM64_R64: return {true, Type::I64};
    default: return {};
    }
}

[[nodiscard]] FamilyVerdict try_exchange(IrBuilder& b, const DecodedInstruction& insn,
                                         u64 next_rip, ValueId& live_flags) {
    const Exchange form = exchange_form(insn.opcode);
    if (form.width == Type::Void) return std::nullopt;
    if (foreign_prefix(insn)) return kPrefixDeclined;
    const Type w = form.width;
    if (insn.operand_count < 2 || !is_gpr_operand(insn.operands[1], w))
        return kOperandDeclined;
    const auto& dst = insn.operands[0];
    const bool in_memory = dst.type == mem_operand_type(w);
    if (!in_memory && (insn.prefixes.lock || !is_gpr_operand(dst, w)))
        return kOperandDeclined;
    const GuestReg source_reg = gpr_operand(insn, insn.operands[1], w);

    ValueId address = kInvalidValue;
    if (in_memory) {
        address = rm_address(b, insn, dst, w, next_rip);
        if (address == kInvalidValue) return kOperandDeclined;
    }
    const ValueId source = b.gpr_read(source_reg);
    // XCHG with memory is locked with or without the prefix (Intel SDM
    // Vol. 2D XCHG); XADD only with it.
    const bool atomic = in_memory && (!form.add || insn.prefixes.lock);
    const ValueId old = atomic
        ? b.atomic_rmw(form.add ? AtomicKind::Add : AtomicKind::Swp, address, source,
                       kMemFaultState)
        : in_memory ? b.load(w, address, kMemFaultState)
                    : b.gpr_read(gpr_operand(insn, dst, w));
    if (!form.add) {
        if (!in_memory) b.gpr_write(gpr_operand(insn, dst, w), source);
        b.gpr_write(source_reg, old);
        return kBuilt;
    }
    const ValueId sum = b.binary(Op::Add, w, old, source);
    if (in_memory && !atomic) b.store(w, address, sum, kMemFaultState);
    live_flags = b.def_flags(flag_record(kAddRecords.at(w)), source, sum);
    // SRC first and DEST last: `xadd cl, cl` keeps the sum.
    b.gpr_write(source_reg, old);
    if (!in_memory) b.gpr_write(gpr_operand(insn, dst, w), sum);
    return kBuilt;
}

}  // namespace

FamilyVerdict try_long_mode_atomics(IrBuilder& builder, const DecodedInstruction& insn,
                                    u64 next_rip, ValueId& live_flags) {
    if (const auto v = try_locked_alu(builder, insn, next_rip, live_flags)) return v;
    if (const auto v = try_cmpxchg(builder, insn, next_rip, live_flags)) return v;
    return try_exchange(builder, insn, next_rip, live_flags);
}

}  // namespace vitreo::cpu::jit::ir
