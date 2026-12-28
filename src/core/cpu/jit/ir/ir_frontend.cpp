// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_frontend.cpp
/// @brief Decoded x86 -> canonical IR. See `ir_frontend.hpp` for the scope of
///        this increment and why each excluded family is excluded.
///
/// ## The flag-record operand contract
///
/// A `DefFlags` node names a `CpuState::FlagState::FlagOp`, and that record has
/// two payload words whose meaning is per-op. This frontend fixes the mapping
/// once, here, so the backend never has to guess:
///
///   `DefFlags` operand 0 -> `flag_src`,  operand 1 -> `flag_dst`.
///
/// That is the same order `FlagState::materialize` reads (flag_state.hpp): for
/// `Add32` it reconstructs the original destination as `flag_dst - flag_src`,
/// for `Sub32` as `flag_dst + flag_src`, and for `Neg32` it computes
/// `0 - flag_src` against `flag_dst`. Getting this backwards produces flags
/// that are wrong only for asymmetric operands, which parity tests built from
/// symmetric ones would not catch -- so the mapping is asserted by name in the
/// unit tests rather than left to the reader.
///
/// The logic ops (`And32`/`Or32`/`Xor32`) read only `flag_dst`; operand 0 is
/// still supplied so every ALU node has one shape.
///
/// ## Why every accepted op publishes a record
///
/// `FlagRepr::InCpuStateRecord` is the architecturally authoritative home, and
/// it is correct at every point including a fault. Choosing a cheaper
/// representation -- proving the definition dead, or keeping it in host NZCV for
/// a nearby consumer -- is milestone M3's flag-demand analysis, and it is a
/// *pass over this output*, not a frontend decision. The frontend's job is to
/// state the semantics; deciding what need not be computed is the middle-end's.
///
/// ## Layout
///
/// This file keeps `build_block` and `decline_reason_name`. The admission
/// tables are in `ir_frontend_forms.cpp`, the 32-bit frontend in
/// `ir_frontend32.cpp`, the long-mode frontend in `ir_frontend64*.cpp`, and
/// the coverage telemetry in `ir_frontend_stats.cpp`.

#include "ir_frontend.hpp"
#include "ir_frontend_internal.hpp"

#include "ir_passes.hpp"

#include "core/cpu/decode/decoder.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace vitreo::cpu::jit::ir {

const char* decline_reason_name(DeclineReason reason) noexcept {
    switch (reason) {
        case DeclineReason::None:                return "none";
        case DeclineReason::NoInstructions:      return "no-instructions";
        case DeclineReason::Bitness64:           return "bitness-64";
        case DeclineReason::BlockTooLong:        return "block-too-long";
        case DeclineReason::UnsupportedPrefix:   return "unsupported-prefix";
        case DeclineReason::UnsupportedOpcode:   return "unsupported-opcode";
        case DeclineReason::UnsupportedOperand:  return "unsupported-operand";
        case DeclineReason::UnsupportedWidth:    return "unsupported-width";
        case DeclineReason::VerifierRejected:    return "verifier-rejected";
        case DeclineReason::BackendUnsupported:  return "backend-unsupported";
        case DeclineReason::BackendRegisterPressure:
                                                 return "backend-reg-pressure";
        case DeclineReason::BranchReach:         return "branch-reach";
    }
    return "?";
}

#include "ir_decoded_plan.inc"

static thread_local u64 rejections;
u64 verifier_rejections() noexcept { return rejections; }

BuildResult build_block(const DecodedInstruction* insns, const u64* rips,
                        u32 count, u64 entry_rip, bool is_64bit,
                        bool recovery_available, IrBlock& out,
                        std::string* verifier_why, u16 recovery_gprs,
                        const u8* cfg_dispatch_sites, bool reuse_decoded,
                        SegmentBuild* segment) {
    if (segment != nullptr) segment->accepted = 0;
    out.clear();
    out.entry_rip = entry_rip;
    out.is_64bit = is_64bit;
    out.recovery_gprs = recovery_gprs;

    BuildResult result{};
    // `site` names the check that declined, because a join or a noncanonical
    // target blames an instruction that is itself supported.
    const auto give_up = [&](DeclineReason reason, u32 index,
                             const char* site = "form") {
        result.ok = false;
        result.reason = reason;
        result.insn_index = index;
        result.blocking_opcode =
            (index < count && insns != nullptr)
                ? static_cast<u32>(insns[index].opcode) : 0u;
        // A segment is a second look at a block already counted.
        if (segment != nullptr) return result;
        stats::record(result);
        if (stats::per_block_log()) {
            std::fprintf(stderr,
                "[ir-decline] block=0x%llx insn=0x%llx %s %s opcode=%s\n",
                static_cast<unsigned long long>(entry_rip),
                static_cast<unsigned long long>(
                    index < count && rips != nullptr ? rips[index] : 0),
                decline_reason_name(reason), site,
                index < count && insns != nullptr
                    ? opcode_name(insns[index].opcode) : "-");
        }
        return result;
    };

    if (insns == nullptr || rips == nullptr || count == 0)
        return give_up(DeclineReason::NoInstructions, kNoInsnIndex);
    if (count > kMaxBlockInsns)
        return give_up(DeclineReason::BlockTooLong, kNoInsnIndex);

    // Census of what the guest actually executes, taken before any decline so
    // the denominator is every block Tier 1 was asked about rather than every
    // block it accepted. Answers the M9 demand question -- how much SSE is
    // there to migrate -- without depending on the first-blocker histogram,
    // which cannot see an SSE instruction in a block that declined earlier for
    // another reason.
    if (segment == nullptr) stats::note_block_census(insns, count);

    ReturnPlan* copy = nullptr;
    if (reuse_decoded && is_64bit && !cfg_dispatch_sites && count >= 8 && count <= 48 &&
        !stats::enabled() &&
        (insns[count - 1].opcode == Opcode::RET_NEAR ||
         insns[count - 1].opcode == Opcode::RET_NEAR_IMM16)) {
        static thread_local ReturnPlan slots[8];
        // A second sighting justifies capture. Hash collisions can only
        // change admission, since replay compares the complete input.
        u32 tag = count;
        for (u32 i = 0; i < count; ++i)
            tag = tag * 31 + static_cast<u32>(insns[i].opcode);
        copy = &slots[(tag >> 16) % std::size(slots)];
        if (copy->recent != tag) {
            copy->recent = tag;
            copy = nullptr;
        }
        u64 rip = entry_rip;
        for (u32 i = 0; copy && i < count; ++i) {
            if ((rip >> 47) != 0 || !insns[i].length || rip != rips[i] ||
                insns[i].operand_count > MAX_OPERANDS) {
                copy = nullptr;
                break;
            }
            rip += insns[i].length;
        }
        if (copy && copy->replay(insns, count, entry_rip, recovery_available, out) &&
            verify(out, nullptr)) {
            ++return_replays;
            result.ok = true;
            result.reason = DeclineReason::None;
            result.insn_index = kNoInsnIndex;
            return result;
        }
        if (copy) {
            out.clear();
            out.entry_rip = entry_rip;
            out.is_64bit = true;
            out.recovery_gprs = recovery_gprs;
        }
    }
    // A skipped call is a side exit, not a control-flow merge. The
    // decoded-plan cache is per instruction and cannot encode a decision
    // that depends on the displacement and the next three boundaries.
    bool interior_call = false;
    if (is_64bit) {
        for (u32 i = 2; i + 1 < count; ++i)
            if (insns[i].opcode == Opcode::CALL_REL32) {
                interior_call = true;
                break;
            }
    }
    // A branch to a later instruction of the trace makes that instruction a
    // join. Neither cache can encode one: whether an instruction starts with a
    // `Join` depends on other instructions' displacements.
    bool joins = false;
    if (is_64bit) {
        for (u32 i = 0; i + 2 < count && !joins; ++i) {
            if (insns[i].operand_count == 0 ||
                (insns[i].operands[0].type != OperandType::Rel8 &&
                 insns[i].operands[0].type != OperandType::Rel32)) continue;
            const u64 target = rips[i] + insns[i].length +
                               static_cast<u64>(insns[i].operands[0].imm);
            for (u32 k = i + 2; k < count && !joins; ++k) joins = rips[k] == target;
        }
    }
    std::vector<u64> join_targets;   // of the mid-block Jcc built so far
    bool record = false;
    DecodedPlan* plan = reuse_decoded && !interior_call && !joins && is_64bit && !cfg_dispatch_sites
        ? select_plan(insns, count, record) : nullptr;
    if (plan && !record) out.insts.reserve(plan->ops.size());
    IrBuilder builder(out);
    // The most recent flag definition, so a Jcc can name the value it tests.
    // A running variable rather than a search because that is exactly the
    // architectural fact: x86 has one flags register, and the last writer owns
    // it. When block input values arrive (M2), this starts at the block's
    // incoming flags value instead of "none".
    ValueId live_flags = kInvalidValue;
    for (u32 i = 0; i < count; ++i) {
        if (plan) {
            if (record) {
                plan->steps[i] = {out.insts.size(), out.next_value, live_flags};
            } else if (plan->replay(i, insns[i], rips[i], out, live_flags)) {
                ++replayed;
                continue;
            }
        }
        builder.set_rip(rips[i]);
        builder.set_cfg_dispatch_site(cfg_dispatch_sites != nullptr &&
                                      cfg_dispatch_sites[i] != 0);
        const u64 next_rip = rips[i] + insns[i].length;
        const usize before = out.insts.size();
        const ValueId values_before = out.next_value;
        if (std::find(join_targets.begin(), join_targets.end(), rips[i]) !=
            join_targets.end())
            live_flags = builder.join(live_flags);
        const InsnVerdict verdict = is_64bit
            ? build_long_mode_insn(builder, insns[i], next_rip, live_flags)
            : build_insn(builder, insns[i], next_rip, live_flags);
        if (!verdict.ok) {
            if (segment == nullptr || i == 0) return give_up(verdict.reason, i);
            out.insts.resize(before);
            out.next_value = values_before;
            count = i;
            segment->open_end = true;
            break;
        }
        for (usize j = before; j < out.insts.size(); ++j) {
            const Inst& in = out.insts[j];
            if (in.op == Op::DefFlags) live_flags = in.result;
            // Intel SDM Vol. 2 JMP/CALL/Jcc (64-bit mode): a non-canonical
            // target is #GP(0) AT the branch with nothing committed
            // (tools/oracle_probe/noncanonical_branch_probe.expected). Every
            // target here is a translation-time constant, so such a block is
            // left to the interpreter, which raises it exactly; the decline
            // names the branch itself.
            if (is_64bit && (in.op == Op::Jcc || in.op == Op::Jmp ||
                             in.op == Op::CondExit)) {
                const u64 t = in.branch.target;
                if (static_cast<u64>(static_cast<i64>(t << 16) >> 16) != t) {
                    return give_up(DeclineReason::UnsupportedOperand, i,
                                   "noncanonical-target");
                }
                if (joins && in.op == Op::Jcc) join_targets.push_back(t);
            }
        }
        if (interior_call && i + 3 < count && out.insts.size() > before &&
            insns[i + 1].opcode == Opcode::MOV_R32_IMM32 &&
            insns[i + 2].opcode == Opcode::CALL_REL32) {
            auto& guard = out.insts.back();
            if (guard.op == Op::Jcc && guard.branch.target == rips[i + 3] &&
                guard.branch.fallthrough == rips[i + 1]) {
                // Intel SDM Vol. 2 Jcc pairs complementary conditions by
                // bit zero. On the cold edge restart at the MOV, before
                // committing the argument, the return slot or RSP.
                guard.branch.cond ^= 1;
                std::swap(guard.branch.target, guard.branch.fallthrough);
                guard.op = Op::CondExit;
                if (joins) join_targets.pop_back();
                i += 2;
            }
        }
    }

    out.open_end = segment != nullptr && segment->open_end;

    // Capture before Jcc conversion, flag demand, recovery and optimization.
    // Do not admit this copy until the original passes verification.
    if (record) plan->capture(insns, count, out, live_flags);

    // A trace continues past its conditional branches along the fall-through
    // (block_decoder.cpp), so every Jcc but the last is a side exit: taken
    // leaves the block, not-taken runs on. The frontend built each from the
    // live flags at its position, which is the operand a CondExit requires.
    //
    // In long mode a branch to a LATER instruction of this block stays in it:
    // that instruction starts with a `Join`. Leaving to the target instead is
    // correct too, but puts a block exit on every taken edge; on always-taken
    // skips (jit_bench many_blocks, submem_jcc) that measured 1.3-1.65x slower
    // than the in-place join.
    //
    // A branch BACK is a loop. To this block's own start, the exit stub loops
    // in place (ir_snap_flush_cold_exits). To any other instruction it leaves,
    // and the block that starts there is the one that loops.
    for (usize j = 0; j + (out.open_end ? 0 : 1) < out.insts.size(); ++j) {
        Inst& branch = out.insts[j];
        if (branch.op != Op::Jcc) continue;
        branch.op = Op::CondExit;
        for (usize k = j + 1; k < out.insts.size() && joins; ++k) {
            if (out.insts[k].op == Op::Join &&
                out.insts[k].guest_rip == branch.branch.target) {
                branch.branch.internal = true;
                break;
            }
        }
    }

    // A terminal Jcc may be followed by NOPs, which lower to nothing. Its
    // not-taken edge then runs through them, so it leaves at the block's end.
    if (!out.insts.empty() && out.insts.back().op == Op::Jcc)
        out.insts.back().branch.fallthrough = rips[count - 1] + insns[count - 1].length;

    // Verify structural and encoded fault-state obligations after every pass.
    // Verification does not prove arbitrary semantic equivalence; differential
    // execution tests remain necessary for transformations such as read reuse.
    PassStats pass_stats = run_passes(out, recovery_available);
    if (stats::enabled()) {
        measure_cross_instruction_opportunity(out, pass_stats);
        stats::note_pass_stats(pass_stats);
    }

    // What followed the last branch did nothing (`sar rax, 0` writes back what
    // it read), and the passes removed it: the branch ends the block after all.
    if (!out.open_end && !out.insts.empty() && out.insts.back().op == Op::CondExit) {
        out.insts.back().op = Op::Jcc;
        out.insts.back().branch.fallthrough = rips[count - 1] + insns[count - 1].length;
    }

    // The verifier is a correctness boundary, not a debug convenience: a block
    // that fails it is never emitted, and the failure is counted apart from
    // the coverage gaps so a frontend bug cannot hide as "not supported yet".
    if (!verify(out, verifier_why)) {
        ++rejections;
        return give_up(DeclineReason::VerifierRejected, kNoInsnIndex, "verifier");
    }

    if (copy) copy->capture(insns, rips, count, recovery_available, out);
    if (record) plan->valid = true;
    if (segment != nullptr) segment->accepted = count;
    result.ok = true;
    result.reason = DeclineReason::None;
    result.insn_index = kNoInsnIndex;
    // NOT recorded here. Whether this block is really accepted depends on the
    // backend too, and only the caller knows that; `ir_attempt_block` records
    // the final verdict. Counting an accept here would report coverage the
    // runtime does not have whenever the frontend runs ahead of the emitter.
    return result;
}

}  // namespace vitreo::cpu::jit::ir
