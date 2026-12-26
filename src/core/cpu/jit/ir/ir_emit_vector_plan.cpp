// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_emit_vector_plan.cpp
/// @brief `JitCompiler::ir_plan_vectors`: the V register of every vector value
///        of a snapshot-path block, decided before emission.
///
/// Guest XMM registers have fixed homes, V(16+n) for XMMn with n < 15 -- the
/// numbering of the stencil tier's XMM cache, so the cold stubs and the fault
/// handler need no second map (V31 is the lazy-flag scratch, so XMM15 has
/// none). An SSA vector value never outlives its guest instruction: what
/// crosses instructions is the architectural register in its home, and the
/// emitter tracks which homes are current (IrSnapshotEmitState::xmm_live).
///
/// A value is computed straight into the home it is committed to whenever the
/// home's old contents are dead by then, which is every two-operand SSE
/// instruction. Everything else -- memory operands, XMM15 -- takes one of five
/// temporaries. V2, V3 and V4 are the lowerings' own scratch.

#include "ir_emit_internal.hpp"

#include <algorithm>

namespace vitreo::cpu::jit {

namespace {

constexpr u8 kHomeBase = 16;
constexpr u8 kHomes = 15;
constexpr std::array<u8, 5> kTemps{0, 1, 5, 6, 7};
constexpr u8 kNone = 0xFF;

/// The lowering writes no V register but its own result and V2-V4, on every
/// path: a vector value may be live across it.
bool keeps_vector_values(const ir::Inst& in) noexcept {
    if (in.may_fault) return false;
    switch (in.op) {
    case ir::Op::Const: case ir::Op::GprRead: case ir::Op::GprWrite:
    case ir::Op::Lea: case ir::Op::Trunc: case ir::Op::Zext:
    case ir::Op::Sext: case ir::Op::SegBase:
    case ir::Op::Add: case ir::Op::Sub: case ir::Op::And: case ir::Op::Or:
    case ir::Op::Xor: case ir::Op::Not: case ir::Op::Neg:
    case ir::Op::XmmRead: case ir::Op::XmmWrite:
        return true;
    default:
        return ir::is_vector_op(in.op);
    }
}

}  // namespace

bool JitCompiler::ir_plan_vectors(const ir::IrBlock& block, IrSnapshotPlan& plan,
                                  const std::vector<u32>& last_use) const noexcept {
    plan.vreg.assign(block.next_value, kNone);
    const usize op_count = block.insts.size();
    const auto is_v128 = [](const ir::Operand& o) {
        return o.kind == ir::OperandKind::Value && o.type == ir::Type::V128;
    };
    const auto writes_xmm = [](const ir::Inst& in, u8 n) {
        return in.op == ir::Op::XmmWrite && in.operands[0].reg_index == n;
    };

    for (usize begin = 0, end = 0; begin < op_count; begin = end) {
        const u64 rip = block.insts[begin].guest_rip;
        for (end = begin; end < op_count && block.insts[end].guest_rip == rip;) ++end;

        // The last op that reads a value living in each home or temporary.
        // Such a register is free for op i when that is <= i: every lowering
        // accepts a result register that is also an operand.
        std::array<usize, kHomes> home_busy{};
        std::array<usize, kTemps.size()> temp_busy{};
        const auto home_free = [&](u8 n, usize at) { return home_busy[n] <= at; };
        bool committed = false;
        for (usize i = begin; i < end; ++i) {
            const ir::Inst& in = block.insts[i];
            // A fault after a commit would leave half an instruction behind.
            if (in.may_fault && committed) return false;
            for (u32 k = 0; k < in.operand_count; ++k) {
                if (!is_v128(in.operands[k])) continue;
                const usize def = plan.def_at[in.operands[k].as_value()];
                if (def < begin || def >= i) return false;
            }
            if (in.op == ir::Op::XmmWrite) {
                committed = true;
                const u8 n = in.operands[0].reg_index;
                if (n < kHomes &&
                    plan.vreg[in.operands[1].as_value()] != kHomeBase + n) {
                    // A move into the home replaces whatever lives there.
                    if (!home_free(n, i)) return false;
                }
                continue;
            }
            if (!in.defines_value() || in.type != ir::Type::V128) continue;

            const ir::ValueId v = in.result;
            const usize last = std::max<usize>(last_use[v], i);
            for (usize m = i + 1; m < last; ++m) {
                if (!keeps_vector_values(block.insts[m])) return false;
            }
            if (in.op == ir::Op::XmmRead && in.operands[0].reg_index < kHomes) {
                const u8 n = in.operands[0].reg_index;
                plan.vreg[v] = static_cast<u8>(kHomeBase + n);
                home_busy[n] = std::max(home_busy[n], last);
                continue;
            }
            for (usize w = i + 1; w <= last && w < end; ++w) {
                const ir::Inst& commit = block.insts[w];
                if (commit.op != ir::Op::XmmWrite ||
                    commit.operands[1].as_value() != v ||
                    commit.operands[0].reg_index >= kHomes) continue;
                const u8 n = commit.operands[0].reg_index;
                bool ok = home_free(n, i);
                for (usize m = i + 1; m <= last && ok; ++m) {
                    const ir::Inst& mid = block.insts[m];
                    if (m == w) continue;
                    ok = !writes_xmm(mid, n) &&
                         !(m < w && mid.op == ir::Op::XmmRead &&
                           mid.operands[0].reg_index == n);
                }
                if (!ok) continue;
                plan.vreg[v] = static_cast<u8>(kHomeBase + n);
                home_busy[n] = last;
                break;
            }
            if (plan.vreg[v] != kNone) continue;
            for (usize t = 0; t < kTemps.size(); ++t) {
                if (temp_busy[t] > i) continue;
                plan.vreg[v] = kTemps[t];
                temp_busy[t] = last;
                break;
            }
            if (plan.vreg[v] == kNone) return false;
        }
    }
    return true;
}

}  // namespace vitreo::cpu::jit
