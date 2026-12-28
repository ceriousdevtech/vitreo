// SPDX-License-Identifier: LGPL-2.1-only
// Included inside vitreo::cpu::jit::ir in ir_frontend.cpp.
namespace {
thread_local u64 replayed{};

// A builder step consumes the current SSA numbering and live flag ID.
// Runtime values need not match. A changed step runs the real builder,
// and reuse resumes only where both inputs agree again. No guest pointers,
// pin assignments, optimized IR, recovery proofs or code survive here.
struct DecodedPlan {
    struct Boundary {
        usize offset;
        ValueId next, flags;
        bool reusable{false};
    };
    std::vector<DecodedInstruction> decoded;
    std::vector<Inst> ops;
    std::vector<Boundary> steps;
    u32 pending{}, key{};
    bool valid{};

    static bool same(const DecodedInstruction& x, const DecodedInstruction& y) {
        if (x.opcode != y.opcode || x.length != y.length ||
            x.operand_count != y.operand_count ||
            std::memcmp(&x.prefixes, &y.prefixes, sizeof x.prefixes))
            return false;
        // Compare only the active payload. The padding of Operand and the
        // inactive tail of its union are not part of a decode.
        for (u32 k = 0; k < x.operand_count; ++k) {
            const auto& a = x.operands[k];
            const auto& b = y.operands[k];
            if (a.type != b.type) return false;
            if (is_register_operand(a.type)) {
                if (a.reg != b.reg) return false;
            } else if (is_memory_operand(a.type)) {
                if (std::memcmp(&a.mem, &b.mem, sizeof a.mem)) return false;
            } else if (is_immediate_operand(a.type) || a.type == OperandType::Rel8 ||
                       a.type == OperandType::Rel32) {
                if (a.imm != b.imm) return false;
            } else {
                return false;
            }
        }
        return true;
    }

    bool replay(u32 i, const DecodedInstruction& in, u64 rip, IrBlock& out,
                ValueId& live) const {
        const auto& begin = steps[i];
        if (!begin.reusable || begin.next != out.next_value ||
            begin.flags != live || !same(in, decoded[i]))
            return false;
        const auto& end = steps[i + 1];
        for (usize j = begin.offset; j < end.offset; ++j) {
            out.insts.push_back(ops[j]);
            out.insts.back().guest_rip = rip;
        }
        out.next_value = end.next;
        live = end.flags;
        return true;
    }

    void capture(const DecodedInstruction* in, u32 count, const IrBlock& out,
                 ValueId live) {
        decoded.assign(in, in + count);
        ops = out.insts;
        steps[count] = {ops.size(), out.next_value, live};
        // Long-mode builders consume next_rip for relative addresses,
        // transfers and CALL's pushed return PC. Always rebuild the whole
        // owning instruction, including its canonical-address checks.
        for (u32 i = 0; i < count; ++i) {
            auto& step = steps[i];
            step.reusable = true;
            for (u32 k = 0; k < in[i].operand_count; ++k) {
                const auto& operand = in[i].operands[k];
                if (is_memory_operand(operand.type) && operand.mem.is_rip_relative())
                    step.reusable = false;
            }
            for (usize j = step.offset; j < steps[i + 1].offset; ++j)
                if (is_terminator(ops[j].op) || ops[j].op == Op::CondExit)
                    step.reusable = false;
        }
    }
};

DecodedPlan* select_plan(const DecodedInstruction* in, u32 count, bool& record) {
    // Bound per-thread storage and avoid copying one-off traces. The hash
    // selects a candidate only. Every replay compares the actual decode.
    if (count < 6 || count > 48) return nullptr;
    const auto last = in[count - 1].opcode;
    if (last != Opcode::RET_NEAR && last != Opcode::RET_NEAR_IMM16 &&
        last != Opcode::CALL_REL32)
        return nullptr;
    u32 tag = count;
    for (u32 i = 0; i < count; ++i) {
        if (in[i].operand_count > MAX_OPERANDS) return nullptr;
        tag = 31 * tag + static_cast<u32>(in[i].opcode);
    }
    static thread_local DecodedPlan cache[8];
    auto& slot = cache[(tag >> 16) % std::size(cache)];
    const bool repeat = slot.pending == tag;
    slot.pending = tag;
    if (slot.valid && slot.key == tag && slot.decoded.size() == count) return &slot;
    if (!repeat) return nullptr;
    slot.valid = false;
    slot.key = tag;
    slot.steps.resize(count + 1);
    record = true;
    return &slot;
}
} // namespace

u64 decoded_plan_replays() noexcept { return replayed; }

static thread_local u64 return_replays;
u64 verified_return_replays() noexcept { return return_replays; }

namespace {
// A return trace with no RIP-relative memory and only relative side exits
// can move as a unit. Reuse the completed passes only when every decode,
// boundary and recovery input still agrees. Always run the verifier again.
struct ReturnPlan {
    // A skipped CALL consumes no IR. Its displacement can change because
    // the cold edge resumes at the original argument setup.
    struct Patch {
        u32 insn, operand, op;
    };
    std::vector<DecodedInstruction> decoded;
    std::vector<Patch> patches;
    IrBlock block;
    bool recovery{};
    u32 recent{};
    static bool canonical(u64 x) { return static_cast<u64>(static_cast<i64>(x << 16) >> 16) == x; }
    bool replay(const DecodedInstruction* in, u32 count, u64 entry, bool recover, IrBlock& out) {
        if (decoded.size() != count || block.recovery_gprs != out.recovery_gprs ||
            recovery != recover)
            return false;
        usize p = 0;
        for (u32 i = 0; i < count; ++i) {
            if (p < patches.size() && patches[p].insn == i) {
                auto x = in[i];
                const auto k = patches[p++].operand;
                if (x.operand_count <= k || x.operands[k].type != decoded[i].operands[k].type)
                    return false;
                x.operands[k].imm = decoded[i].operands[k].imm;
                if (!DecodedPlan::same(x, decoded[i])) return false;
            } else if (!DecodedPlan::same(in[i], decoded[i]))
                return false;
        }
        out = block;
        const u64 delta = entry - block.entry_rip;
        out.entry_rip = entry;
        for (auto& op : out.insts) {
            op.guest_rip += delta;
            if (op.op == Op::CondExit) {
                op.branch.target += delta;
                if (op.branch.fallthrough != kInvalidRip) op.branch.fallthrough += delta;
                if (!canonical(op.branch.target) || op.branch.target == kInvalidRip) return false;
            }
        }
        for (auto& plan : out.flag_recovery) {
            plan.def_rip += delta;
            if (plan.first_rip == kInvalidRip) continue;   // covers no fault
            plan.first_rip += delta;
            plan.last_rip += delta;
        }
        for (auto patch : patches)
            if (patch.op != ~0u) {
                const auto imm = in[patch.insn].operands[patch.operand].imm;
                auto& op = out.insts[patch.op];
                for (auto& plan : out.flag_recovery)
                    if (plan.def_rip == op.guest_rip) plan.src_imm = static_cast<u32>(imm);
                op.operands[0].payload =
                    op.type == Type::I32 ? static_cast<u32>(imm) : static_cast<u64>(imm);
            }
        return true;
    }
    void capture(const DecodedInstruction* in, const u64* rips, u32 count, bool recover,
                 const IrBlock& out) {
        decoded.clear();
        patches.clear();
        if (out.insts.empty() || out.insts.size() > 256 || !out.insts.back().branch.is_return)
            return;
        for (const auto& op : out.insts) {
            switch (op.op) {
            case Op::GprRead:
            case Op::GprWrite:
            case Op::Lea:
            case Op::CondExit:
            case Op::Load:
            case Op::Store:
            case Op::Const:
            case Op::Add:
            case Op::Sub:
            case Op::Sar:
            case Op::Shr:
            case Op::Shl:
            case Op::Or:
            case Op::And:
            case Op::Xor:
            case Op::Mul:
            case Op::Sext:
            case Op::Trunc:
            case Op::DefFlags:
            case Op::JmpIndirect:
                break;
            default:
                return;
            }
            if (op.op == Op::CondExit &&
                (op.branch.target == kInvalidRip || op.branch.fallthrough == kInvalidRip))
                return;
            if (op.branch.return_site != kInvalidRip ||
                (op.op == Op::JmpIndirect && !op.branch.is_return))
                return;
        }
        for (u32 i = 0; i < count; ++i) {
            if (in[i].opcode == Opcode::CALL_REL32) {
                if (i < 2 || i + 1 >= count || in[i - 1].opcode != Opcode::MOV_R32_IMM32) return;
                bool side = false;
                for (const auto& op : out.insts) {
                    if (op.guest_rip == rips[i] || op.guest_rip == rips[i - 1]) return;
                    if (op.guest_rip == rips[i - 2] && op.op == Op::CondExit &&
                        op.branch.target == rips[i - 1] && op.branch.fallthrough == rips[i + 1])
                        side = true;
                }
                if (!side || in[i].operand_count != 1 ||
                    in[i].operands[0].type != OperandType::Rel32)
                    return;
            }
            for (u32 k = 0; k < in[i].operand_count; ++k) {
                const auto& a = in[i].operands[k];
                if (is_memory_operand(a.type) && a.mem.is_rip_relative()) return;
                if (!is_immediate_operand(a.type) && a.type != OperandType::Rel32) continue;
                if (in[i].opcode == Opcode::CALL_REL32) {
                    patches.push_back({i, k, ~0u});
                    continue;
                }
                if (in[i].opcode != Opcode::MOV_R64_IMM64 && in[i].opcode != Opcode::ADD_EAX_IMM32)
                    continue;
                // Only a single same-instruction use may vary. An ADD may
                // additionally supply the immediate of its own fault recipe.
                u32 found = ~0u;
                for (u32 j = 0; j < out.insts.size(); ++j) {
                    const auto& op = out.insts[j];
                    if (op.guest_rip == rips[i] && op.op == Op::Const) {
                        if (found != ~0u || op.operands[0].payload != static_cast<u64>(a.imm)) return;
                        found = j;
                    }
                }
                if (found == ~0u) return;
                if (!patches.empty() && patches.back().insn == i) return;
                const auto& literal = out.insts[found];
                const bool add = in[i].opcode == Opcode::ADD_EAX_IMM32;
                if (add ? (a.type != OperandType::Imm32 || literal.type != Type::I32)
                        : (a.type != OperandType::Imm64 || literal.type != Type::I64))
                    return;
                unsigned uses = 0;
                for (auto& op : out.insts)
                    for (u32 u = 0; u < op.operand_count; ++u) {
                        auto& v = op.operands[u];
                        if (v.kind != OperandKind::Value || v.as_value() != literal.result)
                            continue;
                        if (op.guest_rip != rips[i] || u != 1 ||
                            op.op != (add ? Op::Add : Op::GprWrite))
                            return;
                        ++uses;
                    }
                if (uses != 1) return;
                for (auto& plan : out.flag_recovery) {
                    if (plan.def_rip == rips[i]) {
                        if (in[i].opcode != Opcode::ADD_EAX_IMM32 || !plan.src_is_imm ||
                            plan.src_imm != static_cast<u64>(a.imm) || plan.dst_is_imm)
                            return;
                        continue;
                    }
                    // A later record may be made from the same literal, which
                    // its plan then holds by value.
                    const auto holds = [&](bool is_imm, u64 imm) {
                        return is_imm && static_cast<u32>(imm) == static_cast<u32>(a.imm);
                    };
                    if (holds(plan.src_is_imm, plan.src_imm) ||
                        holds(plan.dst_is_imm, plan.dst_imm))
                        return;
                }
                patches.push_back({i, k, found});
            }
        }
        if (patches.empty()) return;
        decoded.assign(in, in + count);
        block = out;
        recovery = recover;
    }
};
} // namespace
