// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_mixed_tier.cpp
/// @brief Mixed-tier traces: one x64 translation cut into tier-1 and tier-0
///        segments
///
/// The segment model is described at the declarations
/// (jit_compiler_emit_tails.hpp). compile_emit_mixed_body (jit_compiler.cpp)
/// drives the emission; the planning, the state handed from one segment to
/// the next and the branches between segments are here.

#include "jit_compiler.hpp"

#include "core/cpu/decode/opcodes.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"
#include "flag_liveness.hpp"
#include "jit_compile_internal.hpp"
#include "jit_emit_internal.hpp"
#include "jit_helpers.hpp"
#include "stencils.hpp"

#include <algorithm>
#include <array>

namespace vitreo::cpu::jit {

using namespace jit_detail;

namespace {

/// A tier-1 run this short between two stencil runs costs more at its two
/// boundaries than it saves.
constexpr u32 kMinTier1Run = 3;

}  // namespace

bool JitCompiler::flags_dead_from(const BasicBlock& block, u32 i) noexcept {
    for (; i < block.instruction_count; ++i) {
        const DecodedInstruction& insn = block.instructions[i];
        if (pending_flags_dead_across(insn)) return true;
        if (classify_flag_effect(insn) != FlagEffect::Neutral ||
            instruction_touches_memory(insn)) {
            return false;
        }
    }
    return false;
}

bool JitCompiler::mixed_plan_block(const BasicBlock& block) {
    m_mixed_segs.clear();
    static const bool on = switches::core_jit::jit_mixed_tier.enabled();
    const u32 n = block.instruction_count;
    if (!on || m_force_no_mixed || !block.is_64bit || n < 4 ||
        n > kMaxInsnArmPos || block.instructions.size() != n) {
        return false;
    }
    switch (m_ir_result.reason) {
    case ir::DeclineReason::UnsupportedPrefix:
    case ir::DeclineReason::UnsupportedOpcode:
    case ir::DeclineReason::UnsupportedOperand:
    case ir::DeclineReason::UnsupportedWidth:
    case ir::DeclineReason::BackendUnsupported:
    case ir::DeclineReason::BackendRegisterPressure:
        break;
    default:
        return false;
    }

    std::array<u64, kMaxInsnArmPos> rips;
    std::array<bool, kMaxInsnArmPos + 1> cut{};
    u64 rip = block.start_addr;
    for (u32 i = 0; i < n; ++i) {
        rips[i] = rip;
        rip += block.instructions[i].length;
        // A guarded interior CALL restarts at the MOV in front of it
        // (ir::build_block); a segment boundary would lose that pairing.
        if (i + 1 < n && block.instructions[i].opcode == Opcode::CALL_REL32) {
            return false;
        }
    }
    for (u32 i = 0; i + 1 < n; ++i) {
        const DecodedInstruction& insn = block.instructions[i];
        if (jcc_condition_code(insn.opcode) == 0xFF || insn.operand_count == 0) continue;
        const u64 target = rips[i] + insn.length +
                           static_cast<u64>(static_cast<i64>(insn.operands[0].imm));
        for (u32 k = i + 1; k < n; ++k) cut[k] = cut[k] || rips[k] == target;
    }

    const auto push_stencils = [&](u32 first, u32 count) {
        MixedSegment seg;
        seg.first = first;
        seg.view.start_addr = rips[first];
        seg.view.is_64bit = true;
        seg.view.instruction_count = count;
        seg.view.instructions.assign(block.instructions.begin() + first,
                                     block.instructions.begin() + first + count);
        seg.view.byte_length = static_cast<u32>(
            rips[first + count - 1] +
            block.instructions[first + count - 1].length - rips[first]);
        m_mixed_segs.push_back(std::move(seg));
    };

    u32 tier1_insns = 0;
    u32 attempts = 0;
    for (u32 i = 0; i < n;) {
        u32 end = i + 1;
        while (end < n && !cut[end]) ++end;
        u32 run = i;              // start of the open stencil run
        bool run_flags = false;   // its flags are the ones a reader would see
        const auto extend_run = [&](u32 count) {
            for (u32 k = 0; k < count; ++k, ++i) {
                const DecodedInstruction& insn = block.instructions[i];
                run_flags = run_flags || (!is_jcc_opcode(insn.opcode) &&
                                          classify_flag_effect(insn) != FlagEffect::Neutral);
            }
        };
        while (i < end) {
            if (m_mixed_segs.size() + 2 > kMaxMixedSegments) {
                m_mixed_segs.clear();
                return false;
            }
            // A reader of the run's flags stays with the run, whose emitter
            // can still branch on them in NZCV.
            if (i > run && run_flags &&
                classify_flag_effect(block.instructions[i]) == FlagEffect::Barrier) {
                extend_run(1);
                continue;
            }
            // Each attempt is a build of the rest of the run: past the bound
            // the trace keeps what it has, and its rest is stencils.
            MixedSegment seg;
            const u32 took = ++attempts > 2 * kMaxMixedSegments
                ? 0 : mixed_try_tier1(block, i, end - i, rips[i], seg);
            if (took == 0) {
                extend_run(1);
                continue;
            }
            if (took < kMinTier1Run && i > run && i + took < end) {
                extend_run(took);
                continue;
            }
            if (i > run) push_stencils(run, i - run);
            m_mixed_segs.push_back(std::move(seg));
            tier1_insns += took;
            i += took;
            run = i;
            run_flags = false;
        }
        if (i > run) push_stencils(run, i - run);
    }
    if (tier1_insns * 2 < n) {
        m_mixed_segs.clear();
        return false;
    }
    for (MixedSegment& seg : m_mixed_segs) {
        seg.flags_dead = flags_dead_from(block, seg.first);
    }
    m_ir_result = ir::BuildResult{true, ir::DeclineReason::None,
                                  ir::kNoInsnIndex, 0};
    return true;
}

/// Which tier lowers what of each continuation segment. Called ahead of the
/// block's own attempt, which leaves m_ir_block holding the block.
void JitCompiler::cont_plan_tiers() {
    m_cont_tiers.assign(m_cont_segs.size(), {});
    for (usize k = 0; k < m_cont_segs.size(); ++k) {
        const BasicBlock& seg = m_cont_segs[k];
        if (!ir_gate_open(seg)) continue;
        const bool built = ir_build_block(seg).ok;
        if (built) {
            ir_measure_cross_block_flags();
            m_ir_template_hit = nullptr;
            m_ir_template_fill = nullptr;
            if (ir_emit_feasible(m_ir_block) &&
                (m_ir_plan.snapshot_path || !seg.is_64bit)) {
                MixedSegment whole;
                whole.tier1 = true;
                whole.view = seg;
                std::swap(whole.ir, m_ir_block);
                std::swap(whole.plan, m_ir_plan);
                m_cont_tiers[k].push_back(std::move(whole));
                continue;
            }
            m_ir_result = ir::BuildResult{false, ir_emit_decline_reason(),
                                          ir::kNoInsnIndex, 0};
        }
        if (mixed_plan_block(seg)) m_cont_tiers[k].swap(m_mixed_segs);
    }
    m_mixed_segs.clear();
}

/// Build and allocate the tier-1 segment that starts at instruction @p first
/// and covers at most @p count of them. Returns how many it covers.
u32 JitCompiler::mixed_try_tier1(const BasicBlock& block, u32 first, u32 count,
                                 u64 rip, MixedSegment& seg) {
    BasicBlock& view = seg.view;
    view.start_addr = rip;
    view.is_64bit = true;
    const auto cover = [&](u32 insns) {
        view.instructions.assign(block.instructions.begin() + first,
                                 block.instructions.begin() + first + insns);
        view.instruction_count = insns;
        view.byte_length = 0;
        for (u32 i = 0; i < insns; ++i) {
            view.byte_length += view.instructions[i].length;
        }
    };
    cover(count);
    ir::SegmentBuild request{.open_end = first + count < block.instruction_count};
    if (!ir_build_block(view, &request).ok || request.accepted == 0) return 0;
    if (request.accepted < count) cover(request.accepted);
    if (!request.open_end) {
        ir_measure_cross_block_flags();
    } else if (flags_dead_from(block, first + request.accepted)) {
        mixed_mark_dead_live_out();
    }
    m_ir_template_hit = nullptr;
    m_ir_template_fill = nullptr;
    if (!ir_emit_feasible(m_ir_block) || !m_ir_plan.snapshot_path) return 0;
    // Tier-1 MIN/MAX rely on the exception masks tested at the trace's entry.
    if (ir_block_has_minmax(m_ir_block) &&
        std::any_of(block.instructions.begin(), block.instructions.end(),
                    [](const DecodedInstruction& insn) {
                        return writes_fp_control_word(insn.opcode);
                    })) {
        return 0;
    }
    seg.first = first;
    seg.tier1 = true;
    std::swap(seg.ir, m_ir_block);
    std::swap(seg.plan, m_ir_plan);
    return request.accepted;
}

/// The next segment redefines the flags before anything can see them, so the
/// last record of the segment in m_ir_block is wanted by its own side exit at
/// most: keep it pending (FlagDef::link_miss_only), and the segment's end
/// drops it.
void JitCompiler::mixed_mark_dead_live_out() noexcept {
    auto& insts = m_ir_block.insts;
    usize last = insts.size();
    while (last-- > 0) {
        if (insts[last].op == ir::Op::DefFlags &&
            insts[last].flags.repr != ir::FlagRepr::Dead) {
            break;
        }
    }
    if (last >= insts.size()) return;
    ir::Inst& def = insts[last];
    if (def.flags.repr != ir::FlagRepr::InCpuStateRecord ||
        def.flags.shift_count != 0 || def.flags.record_pinned ||
        def.flags.exit_deferred || def.flags.keep_overlay ||
        def.flags.overlay_live || def.operand_count != 2) {
        return;
    }
    for (usize j = last + 1; j < insts.size(); ++j) {
        const ir::Inst& later = insts[j];
        // A fault would show the record that was not written.
        if (later.may_fault) return;
        for (u32 k = 0; k < later.operand_count; ++k) {
            if (later.operands[k].kind != ir::OperandKind::Value ||
                later.operands[k].as_value() != def.result) {
                continue;
            }
            // A side exit takes the record along (its stub publishes it).
            if (later.op != ir::Op::CondExit) return;
        }
    }
    def.flags.link_miss_only = true;
}

/// compile_reset_emit_state's flow state, as at an entry from code whose
/// registers, XMM and flag record are all in their architectural places.
/// Code-buffer-positioned lists (cold stubs, raise sites, links, fault sites)
/// keep accumulating.
void JitCompiler::reset_segment_flow_state() {
    m_forward_jcc_fixups.clear();
    m_native_ud2_linear_unreachable = false;
    m_block_insn_rip_count = 0;
    m_stack_entry_load_proof = false;
    m_span_stack_proof = false;
    m_span_stack_load_bits[0] = m_span_stack_load_bits[1] = 0;
    m_span_stack_load_bits[2] = m_span_stack_load_bits[3] = 0;
    m_rip_reg_pos = static_cast<usize>(-1);
    // What the entry test proved holds for the whole trace; what the registers
    // hold does not.
    m_window.forget_registers();
    m_field.forget();
    m_field.straight = false;
    m_xmm_v0_forward_in = 0xFF;
    m_xmm_cache = 0;
    // The block's XMM dead-store kills are resolved once, at the end, over
    // every segment: none may span a boundary, so none are taken at all.
    m_xmm_wt_pending = 0;
    m_xmm_dse_site_overflow = true;
    m_xmm_v0_forward_out = 0xFF;
    m_xmm_v0_alias_in = 0xFF;
    m_xmm_v0_alias_out = 0xFF;
    m_x87_d0_forward_in = false;
    m_x87_d0_forward_out = false;
    m_flags.static_lazy_kind = kLazyKindUnknown;
    m_flags.nzcv = NzcvState::None;
    m_fp_class_installed = FpRoundingClass::None;
    m_flags.incoming_nzcv = NzcvState::None;
    m_flags.hold_nzcv = false;
    m_flags.nzcv_hold_depth = 0;
    m_flags.pending_carry_source = CarrySource::Unknown;
    m_flags.incoming_carry_source = CarrySource::Unknown;
    m_pending_stub_store = PendingStubStore{};
    m_incoming_stub_store = PendingStubStore{};
    m_pending_alu32_nz_result = 0xFF;
    m_incoming_alu32_nz_result = 0xFF;
    m_omit_lazy_current = false;
    m_omit_lazy_keep_overlay = false;
    m_link_miss_flags.armed = false;
    m_esp_frame_live = false;
    m_vregs_clobbered = true;
    m_elided_live_current = false;
}

void JitCompiler::mixed_begin_segment(MixedSegment& seg, bool fp_installed) {
    reset_segment_flow_state();
    m_const_ea.valid = false;
    m_window.first = seg.first;
    if (fp_installed) m_fp_class_installed = FpRoundingClass::Sse;
    if (seg.tier1) {
        m_omit_lazy.clear();
        m_elided_span.clear();
        std::swap(seg.ir, m_ir_block);
        std::swap(seg.plan, m_ir_plan);
        m_ir_template_hit = nullptr;
        m_ir_template_fill = nullptr;
        return;
    }
    // Liveness over the segment alone: what is live at its end is published.
    std::vector<StencilFlagRecovery> recovery;
    compute_omit_lazy_flags(seg.view, m_omit_lazy, &recovery, &m_elided_span,
                            /*cross_nzcv_readers=*/!m_force_no_omit,
                            &m_flag_liveness_scratch);
    if (m_force_no_elide) {
        m_omit_lazy.assign(m_omit_lazy.size(), 0);
        m_elided_span.assign(m_elided_span.size(), 0);
        return;
    }
    // Finalization matches the plans to instructions by guest address, so the
    // segments' plans share one list.
    m_stencil_flag_recovery.insert(m_stencil_flag_recovery.end(),
                                   recovery.begin(), recovery.end());
}

/// Forward only, in the guest as well: a backward edge needs the iteration cap
/// or the hop budget.
const JitCompiler::TraceLanding* JitCompiler::trace_landing(
    u64 target, usize branch_pos, u32 part, u64 part_start) const noexcept {
    if (target <= part_start) return nullptr;
    for (const TraceLanding& to : m_trace_landings) {
        if (to.start == target && to.code_pos > branch_pos &&
            (to.part == part || (to.part_start && to.part > part))) {
            return &to;
        }
    }
    return nullptr;
}

void JitCompiler::trace_flush_side_exits() {
    const u64 saved_start = m_block_start_addr;
    for (const IrSideExit& e : m_trace_exits) {
        m_block_start_addr = e.part_start;
        const TraceLanding* const to = trace_landing(e.target, e.branch_pos,
                                                     e.part, e.part_start);
        if (to == nullptr) {
            ir_snap_emit_side_exit(e);
            continue;
        }
        // The segment starts with every register and flag in its architectural
        // place, so what the edge still holds elsewhere is stored on the way.
        const bool publish = (e.has_record || e.has_recipe) && !to->flags_dead;
        const bool stub = publish || e.xmm_dirty != 0;
        const usize dest = stub ? m_code_buf.size() : to->code_pos;
        const i32 disp = cold_branch_disp(e.branch_pos, dest, 19,
                                          "mixed-tier in-trace branch");
        m_code_buf[e.branch_pos] = e.arm >= 0
            ? arm64::b_cond(static_cast<u8>(e.arm), disp)
            : arm64::cbnz_w(0, disp);
        if (!stub) continue;
        if (publish) ir_snap_publish_side_exit_record(e);
        emit_xmm_dse_flush(e.xmm_dirty);
        const usize back = m_code_buf.size();
        emit(0);
        m_code_buf[back] = arm64::b_imm(
            cold_branch_disp(back, to->code_pos, 26, "mixed-tier join"));
    }
    m_trace_exits.clear();
    m_block_start_addr = saved_start;
}

}  // namespace vitreo::cpu::jit
