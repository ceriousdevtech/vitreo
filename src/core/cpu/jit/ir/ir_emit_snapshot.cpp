// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_emit_snapshot.cpp
/// @brief The long-mode / snapshot-backed half of `ir_emit_block`, taken
///        when `m_ir_plan.snapshot_path` is set. Overview and shared
///        helpers are in ir_emit_internal.hpp.

#include <cstdlib>
#include "core/cpu/jit/core_jit_switches.hpp"
#include "ir_emit_snapshot_state.hpp"
#include "core/cpu/lock_prefix.hpp"
#include "core/cpu/jit/translation_store.hpp"
#include "core/cpu/jit/direct_access.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

namespace vitreo::cpu::jit {

namespace {
/// VITREO_JIT_IR_LINK_MISS_PARTS (probe): which parts of
/// VITREO_JIT_IR_JCC_LINK_MISS_FLAGS apply. 1 JMP, 2 Jcc, 4 cold arm.
[[maybe_unused]] unsigned link_miss_parts() {
    static const unsigned parts = [] {
        const char* s = switches::core_jit::jit_ir_link_miss_parts.c_str();
        return (s != nullptr && *s != '\0')
            ? static_cast<unsigned>(std::strtoul(s, nullptr, 0)) : 7u;
    }();
    return parts;
}
}  // namespace

namespace {
// ARM condition encodings (Arm ARM C1.2.4).
constexpr int kArmCs = 0x2;
constexpr int kArmCc = 0x3;
}  // namespace

void JitCompiler::IrSnapshotEmitState::plan_zero_bindings() {
    // Both vectors exist only to serve a ZERO constant: `flags_only` is
    // consulted only where an operand already resolved to the zero
    // register. A block with no zero constant -- most of them -- pays one
    // linear scan instead of two nested ones.
    bool any_zero_const = false;
    for (const ir::Inst& in : ir_block.insts) {
        if (in.op == ir::Op::Const && in.operands[0].payload == 0 &&
            in.type != ir::Type::Flags) {
            any_zero_const = true;
            break;
        }
    }
    if (any_zero_const) {
        std::vector<u8> unsafe(ir_block.next_value, 0);
        std::vector<u8> non_flag_use(ir_block.next_value, 0);
        std::vector<u8> any_use(ir_block.next_value, 0);
        for (const ir::Inst& u : ir_block.insts) {
            for (u32 k = 0; k < u.operand_count; ++k) {
                const auto& operand = u.operands[k];
                if (operand.kind != ir::OperandKind::Value ||
                    operand.type == ir::Type::Flags) continue;
                const ir::ValueId v = operand.as_value();
                any_use[v] = 1;
                if (u.op != ir::Op::DefFlags) non_flag_use[v] = 1;
                const bool address_position =
                    (u.op == ir::Op::Load && k == 0) ||
                    (u.op == ir::Op::Store && k == 0) ||
                    (u.op == ir::Op::AtomicRmw && k == 0) ||
                    (u.op == ir::Op::Lea) ||
                    (u.op == ir::Op::SegBase);
                if (address_position) unsafe[v] = 1;
            }
        }
        for (const ir::Inst& d : ir_block.insts) {
            if (!d.defines_value() || d.type == ir::Type::Flags) continue;
            if (d.op == ir::Op::Const && d.operands[0].payload == 0 &&
                !unsafe[d.result] && any_use[d.result]) {
                bind_zero[d.result] = 1;
            }
            if (any_use[d.result] && !non_flag_use[d.result])
                flags_only[d.result] = 1;
        }
    }
}

void JitCompiler::IrSnapshotEmitState::plan_nzcv_residency() {
    for (const ir::Inst& d : ir_block.insts) {
        if (d.op != ir::Op::DefFlags) continue;
        // A PSTATE-only definition names its producer directly.
        const bool pstate = d.flags.repr == ir::FlagRepr::InPstate &&
                            d.operand_count == 1;
        // INC/DEC's CF merge: the capture runs at the START of the
        // instruction, before the producer, so it cannot disturb the claim.
        const bool merge = ir_is_cf_merge(d);
        if (!pstate && ((d.operand_count != 2 && !merge) ||
                        (d.flags.repr != ir::FlagRepr::InCpuStateRecord &&
                         d.flags.repr != ir::FlagRepr::ByRecipe))) continue;
        if (d.flags.shift_count != 0) continue;
        const ir::NzcvKind kind = d.flags.nzcv;
        if (merge ? kind != ir::NzcvKind::IncDec
                  : (kind != ir::NzcvKind::Sub && kind != ir::NzcvKind::Add &&
                     kind != ir::NzcvKind::And && kind != ir::NzcvKind::Sub8))
            continue;
        const ir::Operand& r = d.operands[pstate ? 0 : 1];
        if (r.kind != ir::OperandKind::Value) continue;
        ir::ValueId v = r.as_value();
        // ADC/SBB publish their result widened for the record; the S-form
        // is the carry op under the widening.
        if (const ir::Inst& w = ir_block.insts[plan.def_at[v]];
            w.result == v && w.op == ir::Op::Zext &&
            w.operands[0].kind == ir::OperandKind::Value) {
            const ir::ValueId inner = w.operands[0].as_value();
            const ir::Inst& c = ir_block.insts[plan.def_at[inner]];
            if (c.result == inner &&
                (c.op == ir::Op::AddCarry || c.op == ir::Op::SubBorrow))
                v = inner;
        }
        resident_kind[v] = kind;
    }
}

void JitCompiler::IrSnapshotEmitState::plan_select_fusion() {
    std::vector<u8> other_use(ir_block.next_value, 0);
    std::vector<u8> select_use(ir_block.next_value, 0);
    for (const ir::Inst& u : ir_block.insts) {
        for (u32 k = 0; k < u.operand_count; ++k) {
            if (u.operands[k].kind != ir::OperandKind::Value) continue;
            const ir::ValueId v = u.operands[k].as_value();
            if (v >= ir_block.next_value) continue;
            const ir::Inst& d = ir_block.insts[plan.def_at[v]];
            if (u.op == ir::Op::Select && k == 0 && d.op == ir::Op::EvalCc &&
                d.result == v && d.guest_rip == u.guest_rip) {
                select_use[v] = 1;
            } else {
                other_use[v] = 1;
            }
        }
    }
    for (ir::ValueId v = 0; v < ir_block.next_value; ++v)
        select_only[v] = select_use[v] && !other_use[v];
}

void JitCompiler::IrSnapshotEmitState::plan_carry_only_conditions() {
    std::vector<u32> uses(ir_block.next_value, 0);
    for (const ir::Inst& u : ir_block.insts) {
        if (u.op == ir::Op::DefFlags && u.flags.repr == ir::FlagRepr::InPstate)
            pstate_flags[u.result] = 1;
        for (u32 k = 0; k < u.operand_count; ++k) {
            if (u.operands[k].kind == ir::OperandKind::Value &&
                u.operands[k].as_value() < ir_block.next_value)
                ++uses[u.operands[k].as_value()];
        }
    }
    for (usize at = 1; at < op_count; ++at) {
        const ir::Inst& u = ir_block.insts[at];
        if (u.op != ir::Op::AddCarry && u.op != ir::Op::SubBorrow) continue;
        const ir::Inst& cc = ir_block.insts[at - 1];
        if (cc.op == ir::Op::EvalCc && cc.result == u.operands[2].as_value() &&
            uses[cc.result] == 1) {
            carry_only[cc.result] = 1;
        }
    }
}

void JitCompiler::IrSnapshotEmitState::plan_self_tests() {
    std::vector<u8> value_use(ir_block.next_value, 0);
    for (const ir::Inst& u : ir_block.insts) {
        for (u32 k = 0; k < u.operand_count; ++k) {
            if (u.operands[k].kind != ir::OperandKind::Value) continue;
            const ir::ValueId v = u.operands[k].as_value();
            if (v >= ir_block.next_value) continue;
            const bool record_dst = u.op == ir::Op::DefFlags && k == 1 &&
                                    u.operand_count == 2;
            if (!record_dst && value_use[v] < 2) value_use[v] = 2;
            else if (record_dst && value_use[v] == 0) value_use[v] = 1;
        }
    }
    const auto emitted_here = [&](ir::ValueId v) {
        return !bind_zero[v] && plan.pin_home[v] == 0xFF &&
               plan.remat_kind[v] == 0;
    };
    for (usize t = 0; t < op_count; ++t) {
        const ir::Inst& test = ir_block.insts[t];
        if (test.op != ir::Op::And || test.operand_count != 2 ||
            (test.type != ir::Type::I32 && test.type != ir::Type::I64) ||
            test.operands[0].kind != ir::OperandKind::Value ||
            test.operands[1].kind != ir::OperandKind::Value ||
            test.operands[0].as_value() != test.operands[1].as_value() ||
            resident_kind[test.result] != ir::NzcvKind::And ||
            value_use[test.result] != 1 || !emitted_here(test.result)) {
            continue;
        }
        // TEST reads the register the producer committed, usually as a
        // fresh read of its pin: look through that read to the value the
        // last same-width write of the register stored.
        ir::ValueId x = test.operands[0].as_value();
        {
            const usize read_at = plan.def_at[x];
            const ir::Inst& read = ir_block.insts[read_at];
            if (read.op == ir::Op::GprRead && read.result == x) {
                const u8 reg = read.operands[0].reg_index;
                for (usize j = read_at; j-- > 0;) {
                    const ir::Inst& w = ir_block.insts[j];
                    if (w.op != ir::Op::GprWrite ||
                        ir::architectural_gpr(w.operands[0].type,
                                              w.operands[0].reg_index) != reg)
                        continue;
                    if (w.operands[0].type == read.type &&
                        w.operands[1].kind == ir::OperandKind::Value)
                        x = w.operands[1].as_value();
                    break;
                }
            }
        }
        const usize p = plan.def_at[x];
        const ir::Inst& producer = ir_block.insts[p];
        if (p >= t || producer.result != x || producer.type != test.type ||
            producer.operand_count != 2 ||
            (producer.op != ir::Op::Add && producer.op != ir::Op::Sub &&
             producer.op != ir::Op::And) ||
            resident_kind[x] != ir::NzcvKind::None || !emitted_here(x)) {
            continue;
        }
        bool neutral_gap = true;
        for (usize j = p + 1; j < t && neutral_gap; ++j) {
            const ir::Inst& mid = ir_block.insts[j];
            neutral_gap = mid.op == ir::Op::GprWrite ||
                mid.op == ir::Op::GprRead || mid.op == ir::Op::Const ||
                (mid.op == ir::Op::DefFlags &&
                 mid.flags.repr == ir::FlagRepr::Dead);
        }
        if (!neutral_gap) continue;
        selftest_src[x] = 1;
        // The elided AND's result aliases the producer's register, so its
        // one reader must find it resident there: pooled, never backed or
        // carried as a survivor, and read by the very next op, in the
        // same segment. Otherwise the AND is still emitted (an ANDS), and
        // only the fusion is kept.
        const ir::ValueId r = test.result;
        const bool aliasable = pooled && t + 1 < op_count &&
            plan.assignment[r] != 0xFF && !plan.needs_backing[r] &&
            !plan.survivor[r] && plan.commit_home[r] == 0xFF &&
            plan.commit_pin[r] == 0xFF &&
            plan.seg_in[t + 1] == plan.seg_out[t] &&
            ir_block.insts[t + 1].op == ir::Op::DefFlags &&
            ir_block.insts[t + 1].operand_count == 2 &&
            ir_block.insts[t + 1].operands[1].kind == ir::OperandKind::Value &&
            ir_block.insts[t + 1].operands[1].as_value() == r;
        if (aliasable) selftest_and[r] = 1;
    }
}

// The block's recovery descriptors are this tier's plans, not the ones
// the stencil planner made for code that is not being emitted.
// Finalization translates them to per-instruction descriptors under the
// block's pin layout, and an active plan makes the raise exit name the
// block, so execute() rebuilds an elided record after a SOFTWARE raise
// as the fault handler does after a hardware fault.
void JitCompiler::ir_snap_adopt_flag_recovery() {
    const ir::IrBlock& ir_block = m_ir_block;
    if (ir_block.is_64bit) {
        if (!m_mixed_active) m_stencil_flag_recovery.clear();
        for (const ir::FlagRecoveryPlan& p : ir_block.flag_recovery) {
            // A recipe only branches use has no descriptor.
            if (!p.active() || p.first_rip == ir::kInvalidRip) continue;
            static_assert(ir::FlagRecoveryPlan::kStored == JitFlagRecovery::kStored &&
                          ir::FlagRecoveryPlan::kStoredWhole ==
                              JitFlagRecovery::kStoredWhole &&
                          ir::FlagRecoveryPlan::kHighByte == JitFlagRecovery::kHighByte);
            StencilFlagRecovery s{};
            s.flag_op = p.flag_op;
            s.recompute_dst = p.recompute_dst;
            s.src_is_imm = p.src_is_imm;
            s.src_reg = p.src_reg;
            s.src_imm = p.src_imm;
            s.dst_is_imm = p.dst_is_imm;
            s.dst_reg = p.dst_reg;
            s.dst_imm = p.dst_imm;
            s.def_rip = p.def_rip;
            s.first_rip = p.first_rip;
            s.last_rip = p.last_rip;
            s.width = p.width;
            s.merge_cf = p.merge_cf;
            s.loop_carried = p.loop_carried;
            s.carry_op = p.carry_op;
            s.carry_width = p.carry_width;
            s.carry_dst = p.carry_dst;
            s.carry_recompute = p.carry_recompute;
            m_stencil_flag_recovery.push_back(s);
        }
    }
}

// An exit-deferred record's operand must sit where nothing between its
// definition and the exit (full-width commits only) can take it: the
// zero register, a guest pin, or the value's own pool register. A
// use-time register (a remat or reload target, a non-pooled scratch) is
// reused by the next op's operands, so the record is published at once.
bool JitCompiler::ir_snap_exit_record_operand_safe(IrSnapshotEmitState& s,
                                                   const ir::Inst& def, u32 k) {
    const ir::Operand& o = def.operands[k];
    if (o.kind != ir::OperandKind::Value || o.type == ir::Type::Flags ||
        o.type == ir::Type::V128) return false;
    const ir::ValueId v = o.as_value();
    const u8 r = s.loc[v];
    if (r == 31) return true;
    if (r == REG_SCRATCH3 || r == REG_SCRATCH4 || r == kIrSurvivor)
        return false;
    for (u8 g = 0; g < 16; ++g) {
        if (pinned_gpr64(g) == r) return true;
    }
    return s.pooled && s.plan.assignment[v] == r;
}

void JitCompiler::ir_snap_publish_record(const IrSnapshotDeferredRecord& r) {
    m_omit_lazy_current = false;
    m_omit_lazy_keep_overlay = false;
    if (r.src_imm) emit_lazy_flag_store_raw(r.op, 31, r.dst, r.wide, &r.imm);
    else if (r.wide) emit_set_lazy_flags64(r.op, r.src, r.dst);
    else emit_set_lazy_flags(r.op, r.src, r.dst);
}

void JitCompiler::ir_snap_flush_pending_record(IrSnapshotEmitState& s) {
    if (!s.pending_record.valid) return;
    ir_snap_publish_record(s.pending_record);
    s.pending_record = IrSnapshotDeferredRecord{};
}

/// Make the record plan @p p describes in CpuState, from the guest registers as
/// they are here. Every value of the IR may be live: X3 and X4 are the only
/// registers written, and host NZCV is left alone.
void JitCompiler::ir_snap_make_record(const ir::FlagRecoveryPlan& p) {
    AttrScope attr_scope(*this, EmitAttribution::Flags);
    using F = CpuState::FlagOp;
    const F op = static_cast<F>(p.flag_op);
    const u64 mask = p.width >= 64 ? ~u64{0} : (u64{1} << p.width) - 1;
    const u32 src_slot = flag_src_offset() >> 3;
    const u32 dst_slot = flag_dst_offset() >> 3;
    const auto operand = [&](bool is_imm, u8 reg, u64 imm, u8 scratch) -> u8 {
        if (is_imm) {
            emit_mov_imm64(scratch, static_cast<i64>(imm & mask));
            return scratch;
        }
        const u8 guest = reg & 0x7Fu;
        u8 host = pinned_gpr64(guest);
        if (host == 0xFF) {
            emit_load_gpr64(scratch, guest);
            host = scratch;
        }
        if ((reg & ir::FlagRecoveryPlan::kHighByte) != 0) {
            emit(arm64::ubfx_w(scratch, host, 8, 8));
            host = scratch;
        }
        return host;
    };
    // Of a register, the readers of these records take the operand's own bits.
    const bool logic = is_logic_flag_op(op);
    bool ok = p.active() && !p.merge_cf && (p.dst_is_imm || p.dst_imm == 0) &&
              !(p.recompute_dst && p.dst_stored());
    u8 src = REG_SCRATCH3, dst = REG_SCRATCH4;
    bool store_src = false, store_dst = false;
    if (ok && p.recompute_dst) {
        if (p.src_stored()) emit(arm64::ldr_x_uoff(src, REG_CPU_STATE, src_slot));
        else src = operand(p.src_is_imm, p.src_reg, p.src_imm, REG_SCRATCH3);
        const u8 first = operand(p.dst_is_imm, p.dst_reg, p.dst_imm, REG_SCRATCH4);
        switch (op) {
        case F::Add8: case F::Add16: case F::Add32: case F::Add64:
            emit(arm64::add_x(dst, first, src)); break;
        case F::Sub8: case F::Sub16: case F::Sub32: case F::Sub64:
            emit(arm64::sub_x(dst, first, src)); break;
        case F::And8: case F::And16: case F::And32: case F::And64:
            emit(arm64::and_x(dst, first, src)); break;
        case F::Or8: case F::Or16: case F::Or32: case F::Or64:
            emit(arm64::orr_x(dst, first, src)); break;
        case F::Xor8: case F::Xor16: case F::Xor32: case F::Xor64:
            emit(arm64::eor_x(dst, first, src)); break;
        default:
            ok = false;
        }
        store_src = !p.src_stored() && !logic;
        store_dst = true;
    } else if (ok) {
        if (!p.src_stored() && !logic) {
            src = operand(p.src_is_imm, p.src_reg, p.src_imm, REG_SCRATCH3);
            store_src = true;
        }
        if (!p.dst_stored()) {
            dst = operand(p.dst_is_imm, p.dst_reg, p.dst_imm, REG_SCRATCH4);
            store_dst = true;
        }
        // ADC and SBB want the result alone in the slot.
        if (store_dst && p.width <= 32 && !logic && !narrow_record_operands(op)) {
            emit(arm64::ubfx_x(REG_SCRATCH4, dst, 0, p.width));
            dst = REG_SCRATCH4;
        }
    }
    if (!ok) {
        std::fprintf(stderr, "[ir] FATAL: no code makes a record of kind %u from its "
                             "recipe; block 0x%llx\n",
                     static_cast<u32>(p.flag_op),
                     static_cast<unsigned long long>(m_block_start_addr));
        std::abort();
    }
    if (store_src && store_dst)
        emit(arm64::stp_x_off(dst, src, REG_CPU_STATE, static_cast<i32>(dst_slot)));
    else if (store_src)
        emit(arm64::str_x_uoff(src, REG_CPU_STATE, src_slot));
    else if (store_dst && !logic)
        emit(arm64::str_x_uoff(dst, REG_CPU_STATE, dst_slot));
    emit_mov_imm32(REG_SCRATCH3, flag_word_value(op));
    if (store_dst && logic)
        emit(arm64::stp_x_off(REG_SCRATCH3, dst, REG_CPU_STATE,
                              static_cast<i32>(flag_word_offset() / sizeof(u64))));
    else
        emit(arm64::str_w_uoff(REG_SCRATCH3, REG_CPU_STATE, flag_word_offset() >> 2));
    note_lazy_kind_publish(op);
}

/// Something here reads the record of the current definition from CpuState.
void JitCompiler::ir_snap_settle_owed_record(IrSnapshotEmitState& s) {
    if (s.owed_recipe == 0) return;
    ir_snap_make_record(s.ir_block.flag_recovery[s.owed_recipe - 1]);
    s.owed_recipe = 0;
}

/// A `ByRecipe` definition: store the operands its recipe wants kept.
void JitCompiler::ir_snap_store_recipe_operands(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    AttrScope attr_scope(*this, EmitAttribution::Flags);
    const ir::Inst& in = o.in;
    const ir::FlagRecoveryPlan& p = s.ir_block.flag_recovery[in.flags.recipe];
    if (p.src_stored() && p.dst_stored())
        emit(arm64::stp_x_off(o.source(1), o.source(0), REG_CPU_STATE,
                              static_cast<i32>(flag_dst_offset() >> 3)));
    else if (p.src_stored())
        emit(arm64::str_x_uoff(o.source(0), REG_CPU_STATE, flag_src_offset() >> 3));
    else if (p.dst_stored())
        emit(arm64::str_x_uoff(o.source(1), REG_CPU_STATE, flag_dst_offset() >> 3));
    s.owed_recipe = in.flags.recipe + 1u;
    if (in.flags.nzcv != ir::NzcvKind::None &&
        (o.nzcv_before == static_cast<NzcvState>(in.flags.nzcv) ||
         (o.nzcv_before == NzcvState::NzOnly &&
          s.selftest_and[in.operands[1].as_value()]))) {
        m_flags.nzcv = o.nzcv_before;
    }
}

void JitCompiler::ir_snap_emit_remat(IrSnapshotEmitState& s, u8 dst, ir::ValueId value) {
    if (s.plan.remat_kind[value] == 1) {
        if (ir_snap_emit_const_bitmask(dst, s.plan.remat_bits[value], s.plan.remat_wide[value])) return;
        if (s.plan.remat_wide[value]) {
            usize start = m_code_buf.size();
            emit_mov_imm64(dst, static_cast<i64>(s.plan.remat_bits[value]));
            if (s.recording && s.plan.remat_bits[value])
                s.patches.push_back({s.plan.def_at[value], start, dst, 0,
                                     static_cast<u32>(m_code_buf.size() - start), false});
        } else
            emit_mov_imm32(dst, static_cast<u32>(s.plan.remat_bits[value]));
    } else if (s.plan.remat_kind[value] == 3) {
        const u64 disp = s.plan.remat_bits[value];
        const u8 base = s.plan.remat_reg[value];
        emit(disp < 4096u ? arm64::add_x_imm(dst, base, static_cast<u32>(disp))
                          : arm64::sub_x_imm(dst, base, static_cast<u32>(0ull - disp)));
    } else {
        if (s.plan.remat_wide[value]) emit_load_gpr64(dst, s.plan.remat_reg[value]);
        else emit_load_gpr32(dst, s.plan.remat_reg[value]);
    }
}

void JitCompiler::ir_snap_spill_base() {
    emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_JIT_CTX, JIT_CTX_OFF_IR_SPILL_FRAME >> 3));
}

// Hosts a lowering never writes behind this emitter's back: the pool,
// the survivor and the pins. Not the remat homes: another operand of the
// reading op may be rematerialized into one (and X5 is also the
// SetCf/SetOf lowering's temporary).
bool JitCompiler::ir_snap_forwardable_host(u8 host) {
    if (host == REG_SCRATCH0 || host == REG_SCRATCH1 || host == REG_SCRATCH2 ||
        host == kIrSurvivor) {
        return true;
    }
    for (u8 g = 0; g < 16; ++g) {
        if (pinned_gpr64(g) == host) return true;
    }
    return false;
}

// A RIP-relative, moffs or displacement-only address is a 64-bit
// constant, and the register about to be handed to the access holds
// exactly it (a constant has no other definition). Telling the linear64
// emitters so lets them decide the reservation and page-crossing
// tests at compile time, as the stencil path's emit_compute_ea64 does
// (m_const_ea); `take_const_ea` ignores it unless nothing has been
// emitted since, and the register matches.
void JitCompiler::ir_snap_note_const_address(IrSnapshotEmitState& s,
                                             const ir::Inst& access) {
    const ir::Operand& a = access.operands[0];
    if (a.kind != ir::OperandKind::Value) return;
    const ir::ValueId v = a.as_value();
    if (s.plan.remat_kind[v] != 1 || !s.plan.remat_wide[v]) return;
    m_const_ea = ConstEa{true, s.loc[v], s.plan.remat_bits[v],
                         m_code_buf.size()};
}

// The record kind a flag reader will find, for the lazy-condition
// evaluator's predicted arm (m_flags.static_lazy_kind). The reader
// names its definition, and when that definition published a record
// in this block the kind byte is that record's: the generic walk
// tests ~20 kinds inline where one is needed. Advisory, exactly as on
// the stencil path -- the arm stays behind the runtime kind and
// overlay guards, so a by-CL shift that skipped its publication, or a
// helper that rewrote the record, takes the helper and is still
// right.
void JitCompiler::ir_snap_predict_lazy_kind(IrSnapshotEmitState& s, usize reader_at) {
    m_flags.static_lazy_kind = kLazyKindUnknown;
    const ir::Inst& reader = s.ir_block.insts[reader_at];
    if (reader.operand_count == 0 ||
        reader.operands[0].kind != ir::OperandKind::Value ||
        reader.operands[0].type != ir::Type::Flags) return;
    const ir::ValueId flags = reader.operands[0].as_value();
    for (usize j = reader_at; j-- > 0;) {
        const ir::Inst& d = s.ir_block.insts[j];
        if (d.op != ir::Op::DefFlags || d.result != flags) continue;
        if ((d.flags.repr == ir::FlagRepr::InCpuStateRecord ||
             d.flags.repr == ir::FlagRepr::ByRecipe) &&
            d.flags.record != FlagState::FlagOp::None) {
            m_flags.static_lazy_kind = static_cast<int>(d.flags.record);
        }
        return;
    }
}

// `edge` is the constant-successor class, as the stencil
// lowering of the same branch passes it, so the
// VITREO_JIT_LINK_EDGES mask means the same thing on both
// tiers (every class but CallRel is enabled by default).
void JitCompiler::ir_snap_exit_to(u64 target, LinkEdge edge) {
    emit_update_rip(target);
    if (!emit_linked_tail_continue(target, edge)) {
        // No link tail was emitted, so this epilogue is the
        // only exit. The record has to be in CpuState before
        // the dispatcher can read it.
        emit_link_miss_flags();
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
}

// IN-BLOCK LOOP, as on the 32-bit IR path and Tier 0: a
// taken edge back to this block's own start branches to
// the body instead of leaving through the tail, up to
// MAX_IN_BLOCK_LOOP_ITERS. Re-entering at the body start is
// sound here: every architectural value is committed at
// the terminator, and the body re-derives everything else
// from pins, CpuState and its own definitions. The cap
// exit falls into the ordinary taken-edge tail, which
// publishes the TARGET rip.
bool JitCompiler::ir_snap_may_loop(u64 target) const {
    // The span may end before an RSP write in this body.
    // Its next iteration needs a fresh entry validation.
    return target == m_block_start_addr && !m_span_stack_proof &&
           !m_window.loop_moves_rsp;
}

/// What a block that ends in a branch to its own start does once on the way in
/// (IrSnapshotEmitState::SelfLoop).
void JitCompiler::ir_snap_begin_self_loop(IrSnapshotEmitState& s) {
    const ir::IrBlock& ir_block = s.ir_block;
    if (!ir_block.is_64bit || ir_block.insts.empty()) return;
    // The fault handler's test for the first iteration, also where the loop
    // below is not made: then every iteration is a first one.
    if (std::any_of(ir_block.flag_recovery.begin(), ir_block.flag_recovery.end(),
                    [](const ir::FlagRecoveryPlan& p) { return p.loop_carried; }))
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_JIT_CTX, JIT_CTX_OFF_LOOP_ENTRY_HOPS >> 2));
    const ir::Inst& last = ir_block.insts.back();
    if (last.op != ir::Op::Jcc || m_mixed_active || m_in_cont_segment ||
        ir_block.insts.front().guest_rip != m_block_start_addr ||
        !ir_snap_may_loop(last.branch.target)) return;
    ir_snap_xmm_begin_loop(s);
    s.loop.active = true;
    s.loop.label = m_code_buf.size();
}

void JitCompiler::ir_snap_loop_back(u64 target) {
    if (!ir_snap_may_loop(target)) return;
    static_assert(MAX_IN_BLOCK_LOOP_ITERS == 0xFFFFu);
    emit(arm64::add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    emit(arm64::tbnz(REG_LOOP_CTR, 16, 8));
    emit(arm64::b_imm(static_cast<i32>(
        m_body_start_pos - m_code_buf.size()) * 4));
    // Undo the increment so the published iteration count
    // stays exact on the exit path.
    emit(arm64::sub_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
}

/// Point a CondExit's branch at `target_pos`: a B.cond, or a CBNZ on the
/// evaluated W0 when `arm` is negative.
void JitCompiler::ir_snap_patch_exit(usize branch_pos, int arm, usize target_pos) {
    const i32 disp = cold_branch_disp(branch_pos, target_pos, 19, "IR side exit");
    m_code_buf[branch_pos] = arm >= 0 ? arm64::b_cond(static_cast<u8>(arm), disp)
                                      : arm64::cbnz_w(0, disp);
}

/// The instruction at `rip` starts with a `Join`: bind the edges that go to
/// it, and reduce what the emitter knows to what every edge agrees on.
///
/// General registers need nothing, since every edge leaves its guest writes in
/// the pins or CpuState. The XMM homes current on all edges stay so, dirty if
/// any edge left them dirty; an edge stores its other dirty ones itself. The
/// flags are in CpuState on every edge (`Op::Join`).
void JitCompiler::ir_snap_bind_join(IrSnapshotEmitState& s, u64 rip) {
    ir_snap_flush_pending_record(s);
    u16 live = s.xmm_live;
    u16 dirty = s.xmm_dirty;
    for (const IrSnapshotEmitState::JoinEdge& e : s.join_edges) {
        if (e.target != rip) continue;
        live = static_cast<u16>(live & e.xmm_live);
        dirty = static_cast<u16>(dirty | e.xmm_dirty);
    }
    ir_snap_xmm_store(s, static_cast<u16>(~live));
    s.xmm_live = live;
    s.xmm_dirty = static_cast<u16>(dirty & live);
    if (s.xmm_homes_persist) m_xmm_cache = live;

    const usize here = m_code_buf.size();
    std::erase_if(s.join_edges, [&](const IrSnapshotEmitState::JoinEdge& e) {
        if (e.target != rip) return false;
        const u16 store = static_cast<u16>(e.xmm_dirty & ~live);
        if (e.record.valid || e.recipe != 0 || store != 0)
            s.join_stubs.push_back({e.branch_pos, e.arm, e.record, store, here, e.recipe});
        else
            ir_snap_patch_exit(e.branch_pos, e.arm, here);
        return true;
    });
    s.written = {};
    m_const_ea.valid = false;
    forget_state_at_join();
}

void JitCompiler::ir_snap_flush_cold_exits(IrSnapshotEmitState& s) {
    if (!s.join_edges.empty()) {
        std::fprintf(stderr, "[ir] FATAL: a branch to 0x%llx has no join; block "
                             "0x%llx\n",
                     static_cast<unsigned long long>(s.join_edges.front().target),
                     static_cast<unsigned long long>(s.ir_block.entry_rip));
        std::abort();
    }
    for (const IrSnapshotEmitState::JoinStub& e : s.join_stubs) {
        ir_snap_patch_exit(e.branch_pos, e.arm, m_code_buf.size());
        if (e.record.valid) ir_snap_publish_record(e.record);
        if (e.recipe != 0) ir_snap_make_record(s.ir_block.flag_recovery[e.recipe - 1]);
        emit_xmm_dse_flush(e.xmm_store);
        const usize at = m_code_buf.size();
        emit(arm64::b_imm(static_cast<i32>(static_cast<i64>(e.join_pos) -
                                           static_cast<i64>(at)) * 4));
    }
    for (const IrSnapshotEmitState::ColdExit& e : s.cold_exits) {
        const IrSideExit exit{e.branch_pos, e.target, e.arm,
                              e.record.valid, e.record.op, e.record.src,
                              e.record.dst, e.record.wide, e.record.src_imm,
                              e.record.imm, e.recipe != 0,
                              e.recipe != 0 ? s.ir_block.flag_recovery[e.recipe - 1]
                                            : ir::FlagRecoveryPlan{},
                              e.xmm_dirty, m_block_start_addr, m_trace_part};
        if (m_mixed_active || !m_cont_segs.empty()) m_trace_exits.push_back(exit);
        else ir_snap_emit_side_exit(exit);
    }
}

void JitCompiler::ir_snap_publish_side_exit_record(const IrSideExit& e) {
    if (e.has_recipe) ir_snap_make_record(e.recipe);
    if (!e.has_record) return;
    IrSnapshotDeferredRecord record;
    record.valid = true;
    record.op = e.op;
    record.src = e.src;
    record.dst = e.dst;
    record.wide = e.wide;
    record.src_imm = e.src_imm;
    record.imm = e.imm;
    ir_snap_publish_record(record);
}

void JitCompiler::ir_snap_emit_side_exit(const IrSideExit& e) {
    ir_snap_patch_exit(e.branch_pos, e.arm, m_code_buf.size());
    ir_snap_publish_side_exit_record(e);
    emit_xmm_dse_flush(e.xmm_dirty);
    ir_snap_loop_back(e.target);
    emit_update_rip(e.target);
    // Every forward taken edge carries a direct-link patch slot,
    // exactly as the stencil path's mid-block Jcc exits do
    // (emit_flush_mid_jcc_exits): without it every CondExit taken
    // edge pays the L1 probe. Not gated on the block's other
    // slots -- these exits are flushed after the terminal tail,
    // so such a gate takes the slot away whenever the terminal
    // has one (a CALL rel with CallRel links on).
    const bool slot = e.target > m_block_start_addr;
    if (!emit_linked_tail_continue(e.target,
                                   slot ? LinkEdge::MidJcc
                                        : LinkEdge::None)) {
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
}

/// An op the deferral did not plan for publishes the pending exit-deferred
/// record before it can lose the record's operands.
void JitCompiler::ir_snap_guard_pending_record(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (s.pending_record.valid) {
        const bool commit = in.op == ir::Op::GprWrite &&
            (in.operands[0].type == ir::Type::I32 ||
             in.operands[0].type == ir::Type::I64);
        const bool reader = (in.op == ir::Op::CondExit ||
                             (in.op == ir::Op::Jcc &&
                              s.pending_record.link_miss)) &&
            in.operand_count >= 1 &&
            in.operands[0].kind == ir::OperandKind::Value &&
            in.operands[0].as_value() == s.pending_record.flags;
        // The direct JMP that a link-miss-only record was proven for
        // takes it over itself (ir_snap_emit_jmp); flushing here made
        // that path unreachable. Gated with the Jcc form.
        static const bool jmp_take =
            switches::core_jit::jit_ir_jcc_link_miss_flags.enabled();
        const bool jmp_term = jmp_take && (link_miss_parts() & 1u) != 0 &&
            in.op == ir::Op::Jmp &&
            s.pending_record.link_miss;
        // A commit into the register holding an operand overwrites
        // it before the exit -- unless the value already IS that
        // register (computed into its pin, or a 64-bit read of it),
        // when the commit emits nothing there.
        bool hazard = !commit && !reader && !jmp_term;
        if (commit) {
            const u8 pin = pinned_gpr64(in.operands[0].reg_index);
            const ir::ValueId v = in.operands[1].as_value();
            const bool loaded =
                s.ir_block.insts[s.plan.def_at[v]].op == ir::Op::Load;
            const bool in_place = !loaded &&
                (s.plan.commit_pin[v] == pin ||
                 (in.operands[0].type == ir::Type::I64 &&
                  s.plan.pin_home[v] == pin));
            hazard = pin != 0xFF && !in_place &&
                     (pin == s.pending_record.src ||
                      pin == s.pending_record.dst);
        }
        if (hazard) ir_snap_flush_pending_record(s);
    }
}

// ADD/SUB of a constant that fits the 12-bit immediate takes
// the immediate form and never materializes the constant (a
// later use, such as the flag record, still does). A claimed
// S-form uses the constant only as given: `adds x, #-k` and
// `subs x, #k` agree on the result but not on C and V.
namespace {

/// Whether arm64::logical_imm accepts @p value at @p datasize (its checks,
/// without the abort): a rotated run of ones replicated over 2..64 bits.
bool logical_imm_encodable(u64 value, unsigned datasize) {
    const u64 mask = datasize == 64 ? ~u64{0} : (u64{1} << datasize) - 1u;
    if ((value & ~mask) != 0 || value == 0 || value == mask) return false;
    unsigned esize = datasize;
    while (esize > 2) {
        const unsigned half = esize / 2;
        const u64 hmask = (u64{1} << half) - 1u;
        if ((value & hmask) != ((value >> half) & hmask)) break;
        esize = half;
    }
    const u64 emask = esize == 64 ? ~u64{0} : (u64{1} << esize) - 1u;
    u64 e = value & emask;
    for (unsigned rot = 0; rot < esize; ++rot) {
        if ((e & (e + 1)) == 0) return true;
        e = ((e << 1) | (e >> (esize - 1))) & emask;
    }
    return false;
}

/// A64 logical (immediate): AND 0x12/0x92, ORR 0x32/0xB2, EOR 0x52/0xD2,
/// ANDS 0x72/0xF2 in the top byte for W/X.
u32 logical_imm_insn(u32 top_w, bool wide, u8 d, u8 n, u64 bits) {
    const u32 top = wide ? (top_w | 0x80u) : top_w;
    return (top << 24) |
           (arm64::logical_imm("ir_imm_fold", bits, wide ? 64 : 32) << 10) |
           (static_cast<u32>(n & 31) << 5) | (d & 31);
}


bool ir_const_bitmask_on() {
    static const bool on = switches::core_jit::jit_ir_const_bitmask.enabled();
    return on;
}

}  // namespace

/// VITREO_JIT_IR_CONST_BITMASK: one ORR Xd/Wd, ZR, #imm when the constant is
/// a bitmask immediate and MOVZ/MOVN alone cannot build it (popcount masks,
/// 0x0101.., 0x00FF00FF..). ORR (immediate) leaves NZCV alone, like MOVZ/MOVK,
/// so it can sit between a flag producer and its consumer. Returns false
/// (nothing emitted) when the ordinary sequence is as short.
bool JitCompiler::ir_snap_emit_const_bitmask(u8 dst, u64 bits, bool wide) {
    if (!ir_const_bitmask_on()) return false;
    const u64 v = wide ? bits : (bits & 0xFFFFFFFFull);
    if (!logical_imm_encodable(v, wide ? 64 : 32)) return false;
    if (wide) {
        u32 words[4];
        if (encode_mov_imm64(dst, v, words) <= 1) return false;
    } else {
        const u16 lo = static_cast<u16>(v & 0xFFFF), hi = static_cast<u16>(v >> 16);
        if (hi == 0 || lo == 0 || hi == 0xFFFF || lo == 0xFFFF) return false;
    }
    emit(logical_imm_insn(0x32, wide, dst, 31, v));
    return true;
}

void JitCompiler::ir_snap_select_imm12(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // AND/OR/XOR (and TEST) by a constant that is an A64 bitmask immediate.
    if ((in.op == ir::Op::And || in.op == ir::Op::Or || in.op == ir::Op::Xor) &&
        in.operand_count == 2 &&
        in.operands[1].kind == ir::OperandKind::Value &&
        (in.type == ir::Type::I32 || in.type == ir::Type::I64) &&
        in.defines_value() && !s.selftest_src[in.result] &&
        !s.selftest_and[in.result]) {
        const ir::ValueId c = in.operands[1].as_value();
        if (s.plan.remat_kind[c] == 1 && !s.bind_zero[c] &&
            s.plan.pin_home[c] == 0xFF) {
            const u64 raw = s.plan.remat_bits[c];
            const u64 v = o.wide ? raw : (raw & 0xFFFFFFFFull);
            if (logical_imm_encodable(v, o.wide ? 64 : 32)) {
                o.imm1 = true;
                o.imm1_logical = true;
                o.imm1_logical_bits = v;
                return;
            }
        }
    }
    if ((in.op == ir::Op::Add || in.op == ir::Op::Sub) &&
        in.operand_count == 2 &&
        in.operands[1].kind == ir::OperandKind::Value &&
        (in.type == ir::Type::I32 || in.type == ir::Type::I64)) {
        const ir::ValueId c = in.operands[1].as_value();
        // In the immediate forms register 31 as the FIRST operand
        // is SP, so a zero bound there must keep the register form.
        const bool lhs_zero =
            in.operands[0].kind == ir::OperandKind::Value &&
            s.bind_zero[in.operands[0].as_value()];
        if (s.plan.remat_kind[c] == 1 && !s.bind_zero[c] && !lhs_zero &&
            s.plan.pin_home[c] == 0xFF) {
            const u64 raw = s.plan.remat_bits[c];
            const u64 v = o.wide ? raw : (raw & 0xFFFFFFFFull);
            const u64 neg = o.wide ? (0ull - raw)
                : static_cast<u64>(0u - static_cast<u32>(raw));
            if (v < 4096u) {
                o.imm1 = true;
                o.imm1_bits = static_cast<u32>(v);
            } else if (s.claim_kind(in) == ir::NzcvKind::None &&
                       neg < 4096u) {
                o.imm1 = true;
                o.imm1_negated = true;
                o.imm1_bits = static_cast<u32>(neg);
            }
        }
    }
}

/// Give every scalar operand of the op a register: its pin, its pool
/// register, a forwarded host or a use-time rematerialization / reload.
void JitCompiler::ir_snap_place_operands(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // A forwarded operand sits in a pool register the plan considers
    // free, so a LATER operand of this op may be materialized into
    // it. Those are found after the loop and reloaded from CpuState.
    u32 materialized_into = 0;
    struct Forwarded { u32 k; ir::ValueId value; u8 host; };
    Forwarded forwards[4];
    u32 forward_count = 0;
    const auto note_forward = [&](u32 k, ir::ValueId value, u8 host) {
        if (forward_count < 4) forwards[forward_count++] = {k, value, host};
    };
    for (u32 k = 0; k < in.operand_count && !o.emits_nothing; ++k) {
        if (o.imm1 && k == 1) continue;   // encoded in the op
        const auto& operand = in.operands[k];
        if (operand.kind != ir::OperandKind::Value ||
            operand.type == ir::Type::Flags) continue;
        if (operand.type == ir::Type::V128) continue;   // in plan.vreg
        // It names the producer of the claim, and nothing reads the value.
        if (in.op == ir::Op::DefFlags && in.flags.repr == ir::FlagRepr::ByRecipe &&
            k == 1 && !s.ir_block.flag_recovery[in.flags.recipe].dst_stored()) continue;
        const ir::ValueId value = operand.as_value();
        if (s.bind_zero[value]) { s.loc[value] = 31; continue; }
        if (k == 0 && ir_snap_record_source_imm(s, o)) continue;
        if (s.plan.pin_home[value] != 0xFF) { s.loc[value] = s.plan.pin_home[value]; continue; }
        if (s.plan.commit_home[value] != 0xFF && o.at > s.plan.commit_at[value]) {
            s.loc[value] = s.plan.commit_home[value];
            continue;
        }
        if (s.plan.survivor[value]) { s.loc[value] = kIrSurvivor; continue; }
        if (s.plan.commit_pin[value] != 0xFF &&
            s.ir_block.insts[s.plan.def_at[value]].op != ir::Op::Load) {
            s.loc[value] = s.plan.commit_pin[value];
            continue;
        }
        if (s.plan.remat_kind[value] != 0 &&
            (!s.pooled || s.plan.assignment[value] == 0xFF)) {
            // Evicted from the pool: recomputed for this use, in a
            // register outside it; never resident across ops.
            if (s.plan.remat_kind[value] == 2) {
                const u8 held = s.forwarded(s.plan.remat_reg[value],
                                          s.plan.remat_wide[value], o.at);
                if (held != 0xFF && forward_count < 4) {
                    s.loc[value] = held;
                    s.mat_seg[value] = 0xFFFFFFFFu;
                    note_forward(k, value, held);
                    continue;
                }
            }
            const u8 home = kIrRematAt[k < 3 ? k : 2];
            ir_snap_emit_remat(s, home, value);
            s.forget_host(home);
            materialized_into |= 1u << home;
            s.loc[value] = home;
            s.mat_seg[value] = 0xFFFFFFFFu;
            continue;
        }
        const bool spilled = s.pooled && s.plan.assignment[value] == 0xFF;
        const bool resident = s.pooled && !spilled &&
                              s.mat_seg[value] == s.plan.seg_in[o.at];
        if (resident) continue;  // still in its pool register
        // A spilled value reloads for every use into a use-time
        // register outside the pool, and is never resident.
        const u8 home = spilled ? kIrRematAt[k < 3 ? k : 2]
            : s.pooled ? s.plan.assignment[value] : kIrScratch[k];
        u8 held = 0xFF;
        if (s.plan.remat_kind[value] == 2) {
            held = s.forwarded(s.plan.remat_reg[value],
                             s.plan.remat_wide[value], o.at);
        }
        if (held != 0xFF) {
            if (held != home) {
                emit(s.plan.remat_wide[value] ? arm64::mov_x(home, held)
                                            : arm64::mov_w(home, held));
                s.forget_host(home);
                materialized_into |= 1u << home;
            }
        } else if (s.plan.remat_kind[value] != 0) {
            ir_snap_emit_remat(s, home, value);   // in its pool register
            s.forget_host(home);
            materialized_into |= 1u << home;
        } else {
            ir_snap_spill_base();
            emit(arm64::ldr_x_uoff(home, REG_SCRATCH3,
                s.plan.spill_slot[value] * 2));
            s.forget_host(home);
            materialized_into |= 1u << home;
        }
        s.loc[value] = home;
        s.mat_seg[value] = spilled ? 0xFFFFFFFFu : s.plan.seg_in[o.at];
    }
    for (u32 f = 0; f < forward_count; ++f) {
        if ((materialized_into & (1u << forwards[f].host)) == 0) continue;
        // CpuState holds the committed value; the remat home of this
        // operand position is written by nothing else in this op.
        const u8 home = kIrRematAt[forwards[f].k < 3 ? forwards[f].k : 2];
        ir_snap_emit_remat(s, home, forwards[f].value);
        s.forget_host(home);
        s.loc[forwards[f].value] = home;
    }
}

/// Whether a two-operand flag record needs no register for its source
/// (`o.src_imm`): a logic record has none, and a constant is written straight
/// to the record. `cmp eax, 5` needs the 5 in a register for
/// nothing else, and one that a deferred record names would have to stay
/// there until the exit. An inline store still reads a register that holds it.
bool JitCompiler::ir_snap_record_source_imm(const IrSnapshotEmitState& s,
                                            IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.op != ir::Op::DefFlags || in.operand_count != 2 ||
        in.is_vector_compare() || in.flags.shift_count != 0 ||
        in.flags.repr != ir::FlagRepr::InCpuStateRecord) {
        return false;
    }
    if (is_logic_flag_op(in.flags.record)) {
        // The record holds the result alone (emit_lazy_flag_store_raw).
        o.src_imm = true;
        o.src_imm_bits = 0;
        return true;
    }
    const ir::ValueId v = in.operands[0].as_value();
    if (s.plan.remat_kind[v] != 1) return false;
    const bool deferred = in.flags.exit_deferred || in.flags.link_miss_only;
    const bool held = s.plan.pin_home[v] != 0xFF || s.plan.survivor[v] ||
        s.plan.commit_pin[v] != 0xFF ||
        (s.plan.commit_home[v] != 0xFF && o.at > s.plan.commit_at[v]) ||
        (s.pooled && s.plan.assignment[v] != 0xFF &&
         s.mat_seg[v] == s.plan.seg_in[o.at]);
    if (held && !deferred) return false;
    o.src_imm = true;
    o.src_imm_bits = s.plan.remat_bits[v];
    return true;
}

/// Pick the register the op's scalar result is written to and record it.
void JitCompiler::ir_snap_place_result(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.defines_value() && in.type != ir::Type::Flags &&
        in.type != ir::Type::V128) {
        // A spilled result is written to X5 and stored to its slot
        // right after (needs_backing); X5 is outside the pool.
        o.dst = s.pooled ? (s.plan.assignment[in.result] != 0xFF
                            ? s.plan.assignment[in.result] : u8{5})
                     : REG_SCRATCH2;
        // A MOV load may write its destination pin directly: the
        // existing memory primitive commits the load only after a
        // successful access (including its cold helper path). Not
        // when the pin is also the address: the cold path still
        // needs the address it was given.
        if (in.op == ir::Op::Load && o.next < s.ir_block.insts.size()) {
            const auto& commit = s.ir_block.insts[o.next];
            // Only a FULL-width commit may take this shortcut. A
            // narrow one is a bitfield merge, and letting the load
            // write the pin directly would zero-extend over the
            // bits x86 requires it to preserve -- `mov dx,[rcx]`
            // would clear RDX[63:16].
            const ir::Type commit_type = commit.operands[0].type;
            if (commit.op == ir::Op::GprWrite && commit.guest_rip == o.rip &&
                commit_type != ir::Type::I8 && commit_type != ir::Type::I16 &&
                commit.operands[1].as_value() == in.result) {
                const u8 pin = o.wide ? pinned_gpr64(commit.operands[0].reg_index)
                                    : pinned_gpr32(commit.operands[0].reg_index);
                if (pin != 0xFF && pin != s.loc[in.operands[0].as_value()])
                    o.dst = pin;
            }
        }
        if (s.plan.commit_pin[in.result] != 0xFF &&
            !(in.op == ir::Op::Load &&
              s.loc[in.operands[0].as_value()] == s.plan.commit_pin[in.result])) {
            o.dst = s.plan.commit_pin[in.result];
            if (const i8 undo = s.plan.commit_undo[in.result]; undo != 0) {
                if (o.recorded >= kMaxInsnArmPos) {
                    std::fprintf(stderr,
                                 "[ir] FATAL: early RSP commit on an "
                                 "instruction with no fault site; "
                                 "block 0x%llx\n",
                                 static_cast<unsigned long long>(
                                     s.ir_block.entry_rip));
                    std::abort();
                }
                m_insn_rsp_undo[o.recorded] = undo;
            }
        }
        if (s.plan.survivor[in.result]) o.dst = kIrSurvivor;
        // The op is about to write `dst`; its operands are already
        // located.
        s.forget_host(o.dst);
        s.loc[in.result] = o.dst;
        // A spilled result (X5) is reloaded at every use.
        s.mat_seg[in.result] = s.pooled && s.plan.assignment[in.result] == 0xFF &&
                                     o.dst == 5
            ? 0xFFFFFFFFu : s.plan.seg_out[o.at];
    }
}


namespace {
bool ir_jcc_link_miss_on() {
    static const bool on =
        switches::core_jit::jit_ir_jcc_link_miss_flags.enabled();
    return on;
}
}  // namespace

void JitCompiler::ir_snap_emit_jmp(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.branch.return_site == ir::kInvalidRip && s.ir_block.is_64bit &&
        part_next(PartEntry::Jump, in.branch.target)) {
        ir_snap_flush_pending_record(s);
        if (emit_inlined_jump(in.branch.target)) return;
    }
    static const bool relocate_on =
        switches::core_jit::jit_ir_jcc_link_miss_flags.enabled();
    if (relocate_on && s.pending_record.valid && s.pending_record.link_miss &&
        in.branch.return_site == ir::kInvalidRip) {
        if (const u32 mv = relocate_x0_operand(s.pending_record.src,
                                               s.pending_record.dst)) {
            emit(mv);
        }
    }
    if (s.pending_record.valid && s.pending_record.link_miss &&
        in.branch.return_site == ir::kInvalidRip &&
        s.pending_record.src != REG_SCRATCH0 &&
        s.pending_record.dst != REG_SCRATCH0 &&
        s.pending_record.src != 17 && s.pending_record.dst != 17) {
        // emit_update_rip owns X0, and the direct-link slot
        // owns X17/W3/W4, all before the miss-path store.
        m_link_miss_flags.armed = true;
        m_link_miss_flags.op = s.pending_record.op;
        m_link_miss_flags.src = s.pending_record.src;
        m_link_miss_flags.dst = s.pending_record.dst;
        m_link_miss_flags.wide = s.pending_record.wide;
        m_link_miss_flags.src_imm = s.pending_record.src_imm;
        m_link_miss_flags.imm = s.pending_record.imm;
        s.pending_record = IrSnapshotDeferredRecord{};
    } else {
        ir_snap_flush_pending_record(s);
    }
    if (in.branch.return_site != ir::kInvalidRip &&
        s.ir_block.is_64bit) {
        // CALL rel32, as the x64 stencil lowers it: the native
        // call continuation when it applies, otherwise a
        // CallRel tail. No return-address predictor push --
        // ops64.cpp CALL_REL32 measured the RSB probe and its
        // pushes as pure added latency in front of an L1
        // lookup that already hits 97-100% on x64.
        if (emit_linked_call_continue(in.branch.target,
                                      in.branch.return_site)) {
            return;
        }
        ir_snap_exit_to(in.branch.target, LinkEdge::CallRel);
        return;
    }
    // Prime the return-address predictor before linking to the
    // callee, and BEFORE `exit_to` -- `emit_rsb_push` clobbers
    // X2/X16/X17/W3/W4, and the tail wants the target in X0.
    // Without it every matching RET misses its RSB slot, which
    // is most of the 7.7x call/ret regression the 32-bit path
    // already measured.
    if (in.branch.return_site != ir::kInvalidRip)
        emit_rsb_push(in.branch.return_site);
    ir_snap_exit_to(in.branch.target, in.branch.return_site != ir::kInvalidRip
                                  ? LinkEdge::CallRel
                                  : LinkEdge::JmpRel);
}

void JitCompiler::ir_snap_emit_jmp_indirect(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // The target is DATA, so there is no static successor and
    // no compile-time RIP to publish. Unlike the 32-bit path
    // this needs no zero-extending MOV: a long-mode target is
    // already the full 64-bit value.
    if (o.source(0) != REG_SCRATCH0)
        emit(arm64::mov_x(REG_SCRATCH0, o.source(0)));
    if (s.ir_block.is_64bit) {
        // As the x64 stencil lowers RET and CALL/JMP r/m
        // (ops64.cpp): no return-address predictor on either
        // side, and RIP stays register-only on a linked hop --
        // the probe tail publishes it on its miss path, and the
        // fallback below publishes it before the epilogue.
        m_rip_reg_pos = static_cast<usize>(-1);
        // VITREO_JIT_IR_IND_IC: CALL r/m / JMP r/m probe the per-site
        // inline cache before L1, exactly as the stencil tails do
        // (ops/control64.cpp passes the instruction's RIP as the site).
        static const bool ir_ind_ic =
            switches::core_jit::jit_ir_ind_ic.enabled();
        const u64 ic_site =
            (ir_ind_ic && !in.branch.is_return) ? in.guest_rip : 0;
        const bool shadow_ind = ic_site != 0 &&
                                in.branch.return_site != ir::kInvalidRip &&
                                shadow_call_ind_enabled();
        // CALL r/m: a host BL/RET pair with the callee's native RET, as the
        // stencil CALL r/m lowers it (emit_native_indirect_call), unless
        // VITREO_JIT_SHADOW_CALL_IND (default off) returns through the
        // inline-cache hop's BLR instead.
        if (!in.branch.is_return && in.branch.return_site != ir::kInvalidRip &&
            !shadow_ind &&
            emit_native_indirect_call(REG_SCRATCH0, in.branch.return_site)) {
            return;
        }
        // A RET returns natively to the continuation frame of the CALL that
        // pushed exactly this return RIP, as the stencil RET does
        // (emit_native_ret_check); every other case takes the L1 tail.
        if (shadow_ind) m_shadow_call_ret_rip = in.branch.return_site;
        m_ic_emit_ir = true;
        const bool linked_tail = emit_linked_tail_reg(
            REG_SCRATCH0,
            /*try_rsb_first=*/false,
            /*native_ret=*/in.branch.is_return,
            /*api_call_tail=*/!in.branch.is_return, ic_site);
        m_ic_emit_ir = false;
        m_shadow_call_ret_rip = 0;
        if (!linked_tail) {
            emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                                   rip_offset() >> 3));
            emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                                   jit_iters_offset() >> 2));
            emit_epilogue(JitExecResult::Continue);
        }
        return;
    }
    // Intel SDM Vol. 2A CALL: DEST survives the return-address
    // push. Prediction bookkeeping also clobbers X2, which
    // may be the IR value's home. X0 survives that bookkeeping.
    if (in.branch.return_site != ir::kInvalidRip)
        emit_rsb_push(in.branch.return_site);
    emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                           rip_offset() >> 3));
    m_rip_reg_pos = static_cast<usize>(-1);
    // A RET pops the return-address predictor before falling
    // back to the L1 lookup; an indirect JMP has no prediction
    // to make.
    const bool linked =
        in.branch.is_return
            ? emit_linked_tail_ret(REG_SCRATCH0)
            : emit_linked_tail_reg(REG_SCRATCH0,
                                   /*try_rsb_first=*/false,
                                   /*native_ret=*/false,
                                   /*api_call_tail=*/true);
    if (!linked) {
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
}

/// Whether an op after @p at reads the flags value @p flags.
bool JitCompiler::ir_snap_flags_read_later(const IrSnapshotEmitState& s,
                                           usize at, ir::ValueId flags) {
    for (usize i = at + 1; i < s.op_count; ++i) {
        const ir::Inst& in = s.ir_block.insts[i];
        for (u32 k = 0; k < in.operand_count; ++k) {
            if (in.operands[k].kind == ir::OperandKind::Value &&
                in.operands[k].type == ir::Type::Flags &&
                in.operands[k].as_value() == flags) {
                return true;
            }
        }
        if (in.op == ir::Op::DefFlags) break;
    }
    return false;
}

void JitCompiler::ir_snap_emit_cond_exit(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // A mid-trace branch: taken leaves through the ordinary
    // linked exit, or goes to a join further on; not-taken falls
    // through into the next op.
    // Every guest register write before it is committed, and
    // the flags it leaves with were published by the
    // definition it names (eliminate_dead_flags keeps it).
    // `emit_eval_lazy_condition` clobbers W0-W4 and NZCV and
    // may call its helper, which is why the plan ends a
    // segment here; m_flags.nzcv stays None. A B.cond changes
    // nothing: with a further reader (`cmp ; ja ; je`) the
    // claim and the unpublished record stay.
    // The producer's S-form claim survived to here
    // (assign_nzcv_residency) when this maps; otherwise the
    // condition is evaluated into W0. Either way the taken
    // edge branches to an exit emitted after the body.
    const int arm = fused_arm_cond(o.nzcv_before, in.branch.cond,
                                   KindGuarded{});
    IrSnapshotDeferredRecord exit_record{};
    const bool read_later = arm >= 0 &&
        ir_snap_flags_read_later(s, o.at, in.operands[0].as_value());
    if (s.pending_record.valid) {
        // The evaluator reads the record, so an unfused branch
        // needs it published first; a fused one leaves it to
        // the taken edge's stub.
        if (arm < 0) ir_snap_flush_pending_record(s);
        else exit_record = s.pending_record;
        // A link-miss-only record is also the terminator's, unless the
        // next segment of a mixed trace redefines the flags.
        if (!read_later && (!s.pending_record.link_miss || m_mixed_open_end))
            s.pending_record = IrSnapshotDeferredRecord{};
    }
    if (read_later) m_flags.nzcv = o.nzcv_before;
    if (arm < 0) {
        ir_snap_settle_owed_record(s);
        ir_snap_predict_lazy_kind(s, o.at);
        ir_snap_xmm_lazy_condition(s, in.branch.cond);
        m_flags.static_lazy_kind = kLazyKindUnknown;
    }
    if (in.branch.internal) {
        if (in.branch.flags_dead) exit_record = IrSnapshotDeferredRecord{};
        s.join_edges.push_back(IrSnapshotEmitState::JoinEdge{
            m_code_buf.size(), in.branch.target, arm, exit_record, s.xmm_live,
            s.xmm_dirty, in.branch.flags_dead ? 0u : s.owed_recipe});
        emit(0);  // B.cond / CBNZ W0 -> the join, or its stub
        return;
    }
    // The taken edge leaves with every XMM in CpuState: its stub stores the
    // dirty homes, which the branch cannot have changed.
    s.cold_exits.push_back(IrSnapshotEmitState::ColdExit{
        m_code_buf.size(), in.branch.target, arm,
        exit_record, s.xmm_dirty, s.owed_recipe});
    emit(0);  // B.cond / CBNZ W0 -> cold exit
}

/// The record the branch that ends a block still owes, for its two edges.
///
/// A link-miss-only record (VITREO_JIT_IR_JCC_LINK_MISS_FLAGS): both
/// successors redefine the flags before reading them, so each edge
/// stores it only on its miss path. The evaluator of an unfused branch
/// (@p arm negative) reads it from CpuState, so that form publishes it first.
JitCompiler::LinkMissFlags JitCompiler::ir_snap_take_link_miss(IrSnapshotEmitState& s,
                                                               int arm) {
    LinkMissFlags miss{};
    if (s.pending_record.valid && s.pending_record.link_miss && arm >= 0) {
        if (const u32 mv = relocate_x0_operand(s.pending_record.src,
                                               s.pending_record.dst)) {
            emit(mv);
        }
    }
    if (s.pending_record.valid && s.pending_record.link_miss && arm >= 0 &&
        s.pending_record.src != REG_SCRATCH0 &&
        s.pending_record.dst != REG_SCRATCH0 &&
        s.pending_record.src != 17 && s.pending_record.dst != 17) {
        miss.armed = true;
        miss.op = s.pending_record.op;
        miss.src = s.pending_record.src;
        miss.dst = s.pending_record.dst;
        miss.wide = s.pending_record.wide;
        miss.src_imm = s.pending_record.src_imm;
        miss.imm = s.pending_record.imm;
        s.pending_record = IrSnapshotDeferredRecord{};
    } else {
        ir_snap_flush_pending_record(s);
    }
    return miss;
}

/// The branch at the end of a loop (IrSnapshotEmitState::SelfLoop): back to the
/// label while it is taken and the hop budget lasts. CpuState gets the XMM
/// registers and the flag record on the two ways out, behind the branch.
void JitCompiler::ir_snap_emit_loop_jcc(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const int arm = fused_arm_cond(o.nzcv_before, in.branch.cond, KindGuarded{});
    const LinkMissFlags miss = ir_snap_take_link_miss(s, arm);
    if (arm < 0) {
        ir_snap_settle_owed_record(s);
        ir_snap_predict_lazy_kind(s, o.at);
        ir_snap_xmm_lazy_condition(s, in.branch.cond);
        m_flags.static_lazy_kind = kLazyKindUnknown;
    }
    // The label has every loop home current, and only the written ones dirty.
    ir_snap_xmm_store(s, static_cast<u16>(~s.loop.written));
    if (const u16 gone = static_cast<u16>(s.loop.xmm & ~s.xmm_live); gone != 0)
        ir_snap_xmm_load(s, gone);
    m_xmm_cache = 0;
    static_assert(MAX_IN_BLOCK_LOOP_ITERS == 0xFFFFu);
    emit(arm64::add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    const usize budget = m_code_buf.size();
    emit(0);
    const usize back = m_code_buf.size();
    emit(0);
    ir_snap_patch_exit(back, arm, s.loop.label);
    const auto leave = [&](u64 target, LinkEdge edge) {
        // The count is of hops taken: the one that was not, or that the exit
        // counts itself, comes off.
        emit(arm64::sub_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
        emit_xmm_dse_flush(s.xmm_dirty);
        if (s.owed_recipe != 0)
            ir_snap_make_record(s.ir_block.flag_recovery[s.owed_recipe - 1]);
        m_link_miss_flags = miss;
        ir_snap_exit_to(target, edge);
        m_link_miss_flags.armed = false;
    };
    const usize out = m_code_buf.size();
    leave(in.branch.fallthrough, LinkEdge::TermFall);
    m_code_buf[budget] = arm64::tbnz(
        REG_LOOP_CTR, 16, cold_branch_disp(budget, m_code_buf.size(), 14, "loop budget"));
    const i32 to_out = cold_branch_disp(m_code_buf.size(), out, 19, "loop exit");
    emit(arm >= 0 ? arm64::b_cond(static_cast<u8>(arm ^ 1), to_out)
                  : arm64::cbz_w(0, to_out));
    leave(in.branch.target, LinkEdge::TermJcc);
    s.xmm_live = 0;   // nothing follows
    s.xmm_dirty = 0;
    s.owed_recipe = 0;
    if (arm >= 0) vitreo::diagnostics::perf_note_jcc_emit_fused();
}

void JitCompiler::ir_snap_emit_jcc(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    if (s.loop.active) {
        ir_snap_emit_loop_jcc(s, o);
        return;
    }
    const ir::Inst& in = o.in;
    // A loop that is not made as one writes its record like any block.
    ir_snap_settle_owed_record(s);
    // The architectural lazy record stays authoritative for
    // every condition the residency claim does not cover;
    // `fused_arm_cond` is what decides which those are.
    const int arm = fused_arm_cond(o.nzcv_before, in.branch.cond,
                                   KindGuarded{});
    const LinkMissFlags miss = ir_snap_take_link_miss(s, arm);
    if (arm >= 0) {
        // Branch AROUND the taken exit on the inverted
        // condition. ARM64 condition codes invert by toggling
        // their low bit.
        const usize skip = m_code_buf.size();
        emit(0);
        // The in-block loop re-enters this block, which is one of the
        // proven successors: no store on that edge either.
        ir_snap_loop_back(in.branch.target);
        m_link_miss_flags = miss;
        ir_snap_exit_to(in.branch.target, LinkEdge::TermJcc);
        m_code_buf[skip] = arm64::b_cond(
            static_cast<u8>(arm ^ 1),
            static_cast<i32>(m_code_buf.size() - skip) * 4);
        // The taken exit never falls through: the operands are as they
        // were at the branch.
        m_link_miss_flags = miss;
        ir_snap_exit_to(in.branch.fallthrough, LinkEdge::TermFall);
        m_link_miss_flags.armed = false;
        vitreo::diagnostics::perf_note_jcc_emit_fused();
        return;
    }
    ir_snap_predict_lazy_kind(s, o.at);
    emit_eval_lazy_condition(in.branch.cond);
    m_flags.static_lazy_kind = kLazyKindUnknown;
    const usize skip = m_code_buf.size();
    emit(0);
    ir_snap_loop_back(in.branch.target);
    ir_snap_exit_to(in.branch.target, LinkEdge::TermJcc);
    m_code_buf[skip] = arm64::cbz_w(0,
        static_cast<i32>(m_code_buf.size() - skip) * 4);
    ir_snap_exit_to(in.branch.fallthrough, LinkEdge::TermFall);
}

void JitCompiler::ir_snap_emit_gpr_read(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.type == ir::Type::I8 || in.type == ir::Type::I16) {
        // Extract, never alias. Without REX, Reg8 index 4-7 is
        // the HIGH byte of GPR 0-3; `architectural_gpr` and
        // `subregister_lsb` are the single answer to which
        // register and which field, shared with the verifier.
        const u8 index = in.operands[0].reg_index;
        const u8 guest = ir::architectural_gpr(in.type, index);
        const u8 pin = s.ir_block.is_64bit ? pinned_gpr64(guest)
                                         : pinned_gpr32(guest);
        u8 field_src = o.dst;
        if (pin != 0xFF) field_src = pin;
        else if (s.ir_block.is_64bit) emit_load_gpr64(o.dst, guest);
        else emit_load_gpr32(o.dst, guest);
        emit(arm64::ubfx_w(o.dst, field_src,
                           ir::subregister_lsb(in.type, index),
                           in.type == ir::Type::I8 ? 8 : 16));
        return;
    }
    if (const u8 held = pinned_gpr64(in.operands[0].reg_index) == 0xFF
            ? s.forwarded(in.operands[0].reg_index, o.wide, o.at) : u8{0xFF};
        held != 0xFF && held != o.dst) {
        // forget_host(dst) ran above, so `held` is not `dst`'s
        // own stale entry: it still holds the register's value.
        emit(o.wide ? arm64::mov_x(o.dst, held) : arm64::mov_w(o.dst, held));
        return;
    }
    if (o.wide) emit_load_gpr64(o.dst, in.operands[0].reg_index);
    else emit_load_gpr32(o.dst, in.operands[0].reg_index);
}

void JitCompiler::ir_snap_emit_lea(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // Intel SDM Vol. 1 3.3.7: EA wraps at its own width,
    // before Zext and full-width FS/GS addition.
    // base + index << scale in one shifted-register ADD, then
    // the displacement as an immediate when it fits either way
    // round (at a W width the subtraction wraps exactly as
    // the addition would).
    u8 acc = o.source(0);
    if (in.operands[1].kind == ir::OperandKind::Value) {
        const u8 shift = scale_shift(in.operands[2].payload);
        emit(o.wide ? arm64::add_x_lsl(o.dst, o.source(0), o.source(1), shift)
                  : arm64::add_w_lsl(o.dst, o.source(0), o.source(1), shift));
        acc = o.dst;
    }
    const u64 raw = in.operands[3].payload;
    const u64 disp = o.wide ? raw : (raw & 0xFFFFFFFFull);
    const u64 neg = o.wide ? (0ull - raw)
        : static_cast<u64>(0u - static_cast<u32>(raw));
    if (disp == 0) {
        if (acc != o.dst) {
            emit(o.wide ? arm64::mov_x(o.dst, acc) : arm64::mov_w(o.dst, acc));
        }
    } else if (disp < 4096u) {
        emit(o.wide ? arm64::add_x_imm(o.dst, acc, static_cast<u32>(disp))
                  : arm64::add_w_imm(o.dst, acc, static_cast<u32>(disp)));
    } else if (neg < 4096u) {
        emit(o.wide ? arm64::sub_x_imm(o.dst, acc, static_cast<u32>(neg))
                  : arm64::sub_w_imm(o.dst, acc, static_cast<u32>(neg)));
    } else {
        if (o.wide) emit_mov_imm64(REG_SCRATCH3, static_cast<i64>(raw));
        else emit_mov_imm32(REG_SCRATCH3, static_cast<u32>(raw));
        emit(o.wide ? arm64::add_x(o.dst, acc, REG_SCRATCH3)
                  : arm64::add_w(o.dst, acc, REG_SCRATCH3));
    }
}

void JitCompiler::ir_snap_emit_zext(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // A W-form result zeroes bits 63:32, so every zero
    // extension -- including to I64 -- is a W instruction.
    const ir::Type from = in.operands[0].type;
    // A narrow source already zero-extended by construction --
    // the Trunc above, an extracting GprRead, a narrow load --
    // needs no second mask (`movzx ecx, cl`).
    bool extended = false;
    if ((from == ir::Type::I8 || from == ir::Type::I16) &&
        in.operands[0].kind == ir::OperandKind::Value) {
        const ir::Inst& d = s.ir_block.insts[s.plan.def_at[in.operands[0].as_value()]];
        extended = d.result == in.operands[0].as_value() && d.type == from &&
            (d.op == ir::Op::Trunc || d.op == ir::Op::GprRead ||
             d.op == ir::Op::Load);
    }
    if (extended) {
        if (o.dst != o.source(0)) emit(arm64::mov_w(o.dst, o.source(0)));
    } else if (from == ir::Type::I8) emit(arm64::uxtb_w(o.dst, o.source(0)));
    else if (from == ir::Type::I16) emit(arm64::uxth_w(o.dst, o.source(0)));
    else emit(arm64::mov_w(o.dst, o.source(0)));
}

void JitCompiler::ir_snap_emit_sext(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const ir::Type from = in.operands[0].type;
    if (o.wide) {
        if (from == ir::Type::I8) emit(arm64::sxtb_x(o.dst, o.source(0)));
        else if (from == ir::Type::I16) emit(arm64::sxth_x(o.dst, o.source(0)));
        else emit(arm64::sxtw_x(o.dst, o.source(0)));
    } else {
        emit(from == ir::Type::I8 ? arm64::sxtb_w(o.dst, o.source(0))
                                  : arm64::sxth_w(o.dst, o.source(0)));
    }
}

void JitCompiler::ir_snap_emit_load(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.mem.width == ir::Type::V128) {
        ir_snap_emit_vector_access(s, o);
        return;
    }
    // Narrow loads zero-extend into the destination register;
    // a following Sext re-signs it, which is what the guest
    // form asked for.
    ir_snap_note_const_address(s, in);
    // VITREO_JIT_TSO_SCALAR_STACK reads this (scalar_stack_plain); scoped to
    // the one access.
    m_last_ea_stack = in.mem.stack && s.ir_block.is_64bit;
    note_stack_window_address(in.operands[0].as_value(), o.source(0));
    note_field_address(in.operands[0].as_value());
    if (in.mem.width == ir::Type::I8) emit_guest_load8(o.dst, o.source(0));
    else if (in.mem.width == ir::Type::I16)
        emit_guest_load16_64(o.dst, o.source(0));
    else if (o.wide) emit_guest_load64(o.dst, o.source(0));
    else if (s.ir_block.is_64bit) emit_guest_load32_64(o.dst, o.source(0));
    else emit_guest_load32(o.dst, o.source(0));
    m_last_ea_stack = false;
    m_field.straight = false;
    m_const_ea.valid = false;
}

void JitCompiler::ir_snap_emit_store(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.mem.width == ir::Type::V128) {
        ir_snap_emit_vector_access(s, o);
        return;
    }
    // A scalar store carries a live NZCV claim through
    // (assign_nzcv_residency): with the claim set, the store
    // primitive's should_hold_nzcv() preserves the flags --
    // in its cold stub where the check is NZCV-clean, around
    // the access where it is not -- so the claim still holds
    // after it.
    m_flags.nzcv = o.nzcv_before;
    ir_snap_note_const_address(s, in);
    m_last_ea_stack = in.mem.stack && s.ir_block.is_64bit;
    note_stack_window_address(in.operands[0].as_value(), o.source(0));
    note_field_address(in.operands[0].as_value());
    if (in.mem.width == ir::Type::I8) emit_guest_store8(o.source(1), o.source(0));
    else if (in.mem.width == ir::Type::I16)
        emit_guest_store16_64(o.source(1), o.source(0));
    else if (in.mem.width == ir::Type::I64)
        emit_guest_store64(o.source(1), o.source(0));
    else if (s.ir_block.is_64bit) emit_guest_store32_64(o.source(1), o.source(0));
    else emit_guest_store32(o.source(1), o.source(0));
    m_last_ea_stack = false;
    m_field.straight = false;
    m_const_ea.valid = false;
}

void JitCompiler::ir_snap_emit_add(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (s.selftest_src[in.result]) {
        if (o.imm1 && o.imm1_negated)
            emit(o.wide ? arm64::subs_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::subs_w_imm(o.dst, o.source(0), o.imm1_bits));
        else if (o.imm1)
            emit(o.wide ? arm64::adds_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::adds_w_imm(o.dst, o.source(0), o.imm1_bits));
        else
            emit(o.wide ? arm64::adds_x(o.dst, o.source(0), o.source(1))
                      : arm64::adds_w(o.dst, o.source(0), o.source(1)));
        m_flags.nzcv = NzcvState::NzOnly;
        return;
    }
    // INC claims IncDec off the same ADDS: N, Z and V are INC's
    // SF/ZF/OF; fused_arm_cond keeps CF readers off it.
    if (o.imm1) {
        if (const ir::NzcvKind kind = s.claim_kind(in);
            kind == ir::NzcvKind::Add || kind == ir::NzcvKind::IncDec) {
            emit(o.wide ? arm64::adds_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::adds_w_imm(o.dst, o.source(0), o.imm1_bits));
            m_flags.nzcv = static_cast<NzcvState>(kind);
        } else if (o.imm1_negated) {
            emit(o.wide ? arm64::sub_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::sub_w_imm(o.dst, o.source(0), o.imm1_bits));
        } else {
            if (s.recording && !o.wide && o.imm1_bits)
                s.patches.push_back({s.plan.def_at[in.operands[1].as_value()], m_code_buf.size(),
                                     o.dst, o.source(0), 1, true});
            emit(o.wide ? arm64::add_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::add_w_imm(o.dst, o.source(0), o.imm1_bits));
        }
        return;
    }
    if (const ir::NzcvKind kind = s.claim_kind(in);
        kind == ir::NzcvKind::Add || kind == ir::NzcvKind::IncDec) {
        emit(o.wide ? arm64::adds_x(o.dst, o.source(0), o.source(1))
                  : arm64::adds_w(o.dst, o.source(0), o.source(1)));
        m_flags.nzcv = static_cast<NzcvState>(kind);
        return;
    }
    emit(o.wide ? arm64::add_x(o.dst, o.source(0), o.source(1))
              : arm64::add_w(o.dst, o.source(0), o.source(1))); return;
}

void JitCompiler::ir_snap_emit_sub(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (s.selftest_src[in.result]) {
        if (o.imm1 && o.imm1_negated)
            emit(o.wide ? arm64::adds_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::adds_w_imm(o.dst, o.source(0), o.imm1_bits));
        else if (o.imm1)
            emit(o.wide ? arm64::subs_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::subs_w_imm(o.dst, o.source(0), o.imm1_bits));
        else
            emit(o.wide ? arm64::subs_x(o.dst, o.source(0), o.source(1))
                      : arm64::subs_w(o.dst, o.source(0), o.source(1)));
        m_flags.nzcv = NzcvState::NzOnly;
        return;
    }
    if (o.imm1) {
        if (const ir::NzcvKind kind = s.claim_kind(in);
            kind == ir::NzcvKind::Sub || kind == ir::NzcvKind::IncDec) {
            emit(o.wide ? arm64::subs_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::subs_w_imm(o.dst, o.source(0), o.imm1_bits));
            m_flags.nzcv = static_cast<NzcvState>(kind);
        } else if (o.imm1_negated) {
            emit(o.wide ? arm64::add_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::add_w_imm(o.dst, o.source(0), o.imm1_bits));
        } else {
            emit(o.wide ? arm64::sub_x_imm(o.dst, o.source(0), o.imm1_bits)
                      : arm64::sub_w_imm(o.dst, o.source(0), o.imm1_bits));
        }
        return;
    }
    // `cmp reg, 0` in one instruction. Subtracting zero leaves
    // the first operand unchanged, so when nothing but the
    // flag definition wants the result there is nothing to
    // compute: the result IS the first operand, and all that
    // remains is publishing NZCV. Rd is the zero register,
    // which discards.
    if (o.source(1) == 31 && s.flags_only[in.result]) {
        emit(o.wide ? arm64::subs_x(31, o.source(0), 31)
                  : arm64::subs_w(31, o.source(0), 31));
        o.flags_written = true;
        s.loc[in.result] = o.source(0);
        const ir::NzcvKind kind = s.claim_kind(in);
        if (kind == ir::NzcvKind::Sub || kind == ir::NzcvKind::Sub8)
            m_flags.nzcv = static_cast<NzcvState>(kind);
        return;
    }
    if (const ir::NzcvKind kind = s.claim_kind(in);
        kind == ir::NzcvKind::Sub || kind == ir::NzcvKind::Sub8 ||
        kind == ir::NzcvKind::IncDec) {
        emit(o.wide ? arm64::subs_x(o.dst, o.source(0), o.source(1))
                  : arm64::subs_w(o.dst, o.source(0), o.source(1)));
        m_flags.nzcv = static_cast<NzcvState>(kind);
        return;
    }
    emit(o.wide ? arm64::sub_x(o.dst, o.source(0), o.source(1))
              : arm64::sub_w(o.dst, o.source(0), o.source(1))); return;
}

void JitCompiler::ir_snap_emit_and(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (s.selftest_and[in.result] && o.nzcv_before == NzcvState::NzOnly) {
        s.loc[in.result] = o.source(0);
        m_flags.nzcv = NzcvState::NzOnly;
        return;
    }
    if (s.selftest_src[in.result]) {
        emit(o.wide ? arm64::ands_x(o.dst, o.source(0), o.source(1))
                  : arm64::ands_w(o.dst, o.source(0), o.source(1)));
        m_flags.nzcv = NzcvState::NzOnly;
        return;
    }
    if (o.imm1_logical) {
        if (s.claim_kind(in) == ir::NzcvKind::And) {
            emit(logical_imm_insn(0x72, o.wide, o.dst, o.source(0),
                                  o.imm1_logical_bits));
            m_flags.nzcv = NzcvState::And;
            return;
        }
        // Rd = 31 is SP in AND (immediate); a result nobody keeps needs
        // no instruction at all.
        if (o.dst != 31)
            emit(logical_imm_insn(0x12, o.wide, o.dst, o.source(0),
                                  o.imm1_logical_bits));
        return;
    }
    if (s.claim_kind(in) == ir::NzcvKind::And) {
        if (in.type == ir::Type::I8 || in.type == ir::Type::I16) {
            // Narrow: the result (operands are zero-extended,
            // so it is too), then the flags of the operands
            // shifted to the top of the word -- N is bit 7 or
            // 15 of the result, Z its zero test, C and V clear.
            // X17 is a free scratch between ALU ops.
            const u8 shift = in.type == ir::Type::I8 ? 24 : 16;
            emit(arm64::and_w(o.dst, o.source(0), o.source(1)));
            emit(arm64::lsl_w_imm(17, o.source(0), shift));
            emit(arm64::ands_w_lsl(31, 17, o.source(1), shift));
        } else {
            emit(o.wide ? arm64::ands_x(o.dst, o.source(0), o.source(1))
                      : arm64::ands_w(o.dst, o.source(0), o.source(1)));
        }
        m_flags.nzcv = NzcvState::And;
        return;
    }
    emit(o.wide ? arm64::and_x(o.dst, o.source(0), o.source(1))
              : arm64::and_w(o.dst, o.source(0), o.source(1))); return;
}

void JitCompiler::ir_snap_emit_shift(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const bool by_value =
        in.operands[1].kind == ir::OperandKind::Value;
    const u8 n = by_value
        ? 0 : static_cast<u8>(in.operands[1].payload);
    // SAR shifts the field SIGN-extended, or the replicated
    // bit would be the host word's rather than the operand's.
    // SHL and SHR take the zero-extended field as it stands.
    u8 value = o.source(0);
    if (in.op == ir::Op::Sar && in.type == ir::Type::I8) {
        emit(arm64::sxtb_w(o.dst, o.source(0)));
        value = o.dst;
    } else if (in.op == ir::Op::Sar && in.type == ir::Type::I16) {
        emit(arm64::sxth_w(o.dst, o.source(0)));
        value = o.dst;
    }
    if (by_value) {
        const u8 count = o.source(1);
        if (in.op == ir::Op::Shl)
            emit(o.wide ? arm64::lslv_x(o.dst, value, count)
                      : arm64::lslv_w(o.dst, value, count));
        else if (in.op == ir::Op::Shr)
            emit(o.wide ? arm64::lsrv_x(o.dst, value, count)
                      : arm64::lsrv_w(o.dst, value, count));
        else
            emit(o.wide ? arm64::asrv_x(o.dst, value, count)
                      : arm64::asrv_w(o.dst, value, count));
        return;
    }
    // The W form only encodes shifts of 0..31: an I64 shift
    // by 32 or more is not a wider-than-needed encoding, it is
    // an ILLEGAL one, and the block faults with SIGILL. RCL/RCR
    // at 32 bits rotates a 33-bit span and reaches exactly 32.
    if (in.op == ir::Op::Shl)
        emit(o.wide ? arm64::lsl_x_imm(o.dst, value, n)
                  : arm64::lsl_w_imm(o.dst, value, n));
    else if (in.op == ir::Op::Shr)
        emit(o.wide ? arm64::lsr_x_imm(o.dst, value, n)
                  : arm64::lsr_w_imm(o.dst, value, n));
    else
        emit(o.wide ? arm64::asr_x_imm(o.dst, value, n)
                  : arm64::asr_w_imm(o.dst, value, n));
}

void JitCompiler::ir_snap_emit_rotate(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // ARM64 rotates a whole register, so a narrow rotate needs
    // the field DOUBLED first: `v | (v << width)` puts the bits
    // that leave the top back at the bottom, and a plain right
    // shift then lands them. ROL by n is ROR by (width - n).
    const u32 bits = ir::type_bits(in.type);
    if (in.operands[1].kind == ir::OperandKind::Value) {
        // RORV takes its count modulo the width; ROL by n is ROR by -n.
        u8 count = o.source(1);
        if (in.op == ir::Op::Rol) {
            emit(arm64::neg_w(REG_SCRATCH4, count));
            count = REG_SCRATCH4;
        }
        emit(o.wide ? arm64::rorv_x(o.dst, o.source(0), count)
                    : arm64::rorv_w(o.dst, o.source(0), count));
        return;
    }
    const u8 raw = static_cast<u8>(in.operands[1].payload);
    const u8 right = in.op == ir::Op::Ror
        ? raw : static_cast<u8>((bits - raw) % bits);
    if (bits == 64) {
        emit(arm64::ror_x_imm(o.dst, o.source(0), right));
        return;
    }
    if (bits == 32) {
        emit(arm64::ror_w_imm(o.dst, o.source(0), right));
        return;
    }
    emit(arm64::orr_w_lsl(o.dst, o.source(0), o.source(0),
                          static_cast<u8>(bits)));
    emit(arm64::lsr_w_imm(o.dst, o.dst, right));
    // CF and OF are read out of the result, so the bits above
    // the field must not be there.
    emit(bits == 8 ? arm64::uxtb_w(o.dst, o.dst)
                   : arm64::uxth_w(o.dst, o.dst));
}

void JitCompiler::ir_snap_emit_select(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // A condition this instruction's EvalCc took off a live
    // claim is still in NZCV -- nothing between the two in one
    // guest instruction writes it -- so CSEL on it directly.
    if (in.operands[0].kind == ir::OperandKind::Value &&
        s.fused_select_cc[in.operands[0].as_value()] >= 0 &&
        o.nzcv_before != NzcvState::None &&
        s.ir_block.insts[s.plan.def_at[in.operands[0].as_value()]]
                .guest_rip == in.guest_rip) {
        const u8 arm = static_cast<u8>(
            s.fused_select_cc[in.operands[0].as_value()]);
        emit(o.wide ? arm64::csel_x(o.dst, o.source(1), o.source(2), arm)
                  : arm64::csel_w(o.dst, o.source(1), o.source(2), arm));
        m_flags.nzcv = o.nzcv_before;
        return;
    }
    // The condition is a VALUE, not host NZCV, so compare it
    // against zero first -- at the CONDITION's width, which is
    // not necessarily the result's. This destroys any NZCV
    // residency claim, which is why Select is not on the
    // preserving list below (and clobbers_nzcv names it).
    emit(in.operands[0].type == ir::Type::I64
             ? arm64::subs_x(31, o.source(0), 31)
             : arm64::subs_w(31, o.source(0), 31));
    emit(o.wide ? arm64::csel_x(o.dst, o.source(1), o.source(2), 1)
              : arm64::csel_w(o.dst, o.source(1), o.source(2), 1));
}

void JitCompiler::ir_snap_emit_divide(IrSnapshotOp& o) {
    const auto kind = static_cast<ir::DivideKind>(o.in.operands[1].payload);
    emit(arm64::mov_x(1, o.source(0)));
    const auto emit_checked_helper = [this, kind, rip = o.rip]() {
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit_mov_imm32(2, static_cast<u32>(kind));
        emit_host_addr_imm64(16, static_cast<i64>(
            reinterpret_cast<uintptr_t>(&jit_ir_divide)));
        emit_helper_blr();
        const usize to_done = m_code_buf.size();
        emit(0);  // CBZ W0, success

        // The helper commits nothing on #DE. The shared raise exit records
        // this block so recovery can rebuild the pre-DIV lazy flags.
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit_mov_imm64(1, static_cast<i64>(rip));
        emit_host_addr_imm64(16, static_cast<i64>(
            reinterpret_cast<uintptr_t>(&jit_raise_divide_error)));
        emit_helper_blr();
        m_direct_raise_branch_pos.push_back(m_code_buf.size());
        emit(0);  // B .raise -- patched by emit_flush_raise_exit_stub()
        m_code_buf[to_done] = arm64::cbz_w(
            0, static_cast<i32>(m_code_buf.size() - to_done) * 4);
    };

    if (kind == ir::DivideKind::Div64 || kind == ir::DivideKind::Idiv64) {
        defer_cold_arm(emit_checked_native_divide64(kind == ir::DivideKind::Idiv64,
                                                  REG_SCRATCH1),
                       emit_checked_helper, /*semantic_helper=*/false);
    } else {
        emit_checked_helper();
    }
}

void JitCompiler::ir_snap_emit_count_bits(IrSnapshotOp& o) {
    const u8 src = o.source(0);
    const bool wide_src = o.in.operands[0].type == ir::Type::I64;
    switch (o.in.op) {
    case ir::Op::Bswap:
        emit(wide_src ? arm64::rev_x(o.dst, src) : arm64::rev_w(o.dst, src));
        return;
    case ir::Op::Popcnt:
        emit(wide_src ? arm64::fmov_d_from_x(2, src)
                      : arm64::fmov_s_from_w(2, src));
        emit(arm64::cnt_v16b(2, 2));
        emit(arm64::uaddlv_16b(2, 2));
        emit(arm64::fmov_w_from_s(o.dst, 2));
        return;
    default: break;
    }
    // The count is a W result whichever width it came from, so an I64 result
    // costs nothing.
    u8 from = src;
    if (o.in.op == ir::Op::Ctz) {
        emit(wide_src ? arm64::rbit_x(o.dst, src) : arm64::rbit_w(o.dst, src));
        from = o.dst;
    }
    emit(wide_src ? arm64::clz_x(o.dst, from) : arm64::clz_w(o.dst, from));
}

// A LOCKed read-modify-write (Intel SDM Vol. 3A 9.1.2.2): the host atomic in
// place, under the conditions emit_native_lock_rmw (ops/native_lock.cpp)
// documents -- naturally aligned, inside the window, no reason to keep the
// host page in software, no non-atomic writer in flight -- and
// jit_ir_atomic_rmw for everything else. Only X3, X4, X16 and X17 change
// before the result, so the helper arm still finds every operand. A read-only
// page faults at the atomic, which linear_fault reports as the guest's write
// access violation.
void JitCompiler::ir_snap_emit_atomic_rmw(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const auto kind = static_cast<ir::AtomicKind>(in.operands[3].payload);
    const bool cas = kind == ir::AtomicKind::Cas;
    const u32 size = in.type == ir::Type::I8 ? 0u
                   : in.type == ir::Type::I16 ? 1u
                   : in.type == ir::Type::I32 ? 2u : 3u;
    const u8 addr = o.source(0);
    const u8 src = o.source(1);
    const u8 expected = cas ? o.source(2) : u8{31};
    const auto helper = [this, addr, src, expected, dst = o.dst, rip = o.rip,
                         form = (static_cast<u32>(kind) << 4) | size]() {
        emit(arm64::mov_x(4, expected));
        emit(arm64::mov_x(16, addr));
        emit(arm64::mov_x(3, src));
        emit(arm64::mov_x(2, 16));
        // A fault is raised inside the helper, which reports CpuState::rip.
        emit_mov_imm64(5, static_cast<i64>(rip));
        emit(arm64::str_x_uoff(5, REG_CPU_STATE, rip_offset() >> 3));
        emit(arm64::mov_x(0, REG_CPU_STATE));
        emit(arm64::ldr_x_uoff(1, REG_JIT_CTX, JIT_CTX_OFF_MEMORY >> 3));
        emit_mov_imm32(5, form);
        emit_host_addr_imm64(16, static_cast<i64>(
            reinterpret_cast<uintptr_t>(&jit_ir_atomic_rmw)));
        emit_helper_blr();
        emit_exit_if_pending_raise();
        if (dst != 0) emit(arm64::mov_x(dst, 0));
    };
    static const bool native = switches::core_jit::jit_native_lock.enabled();
    if (!native || lock_prefix_force_exclusive() || !m_cfg.linear64 ||
        !m_linear_base_pinned || !m_cfg.linear64_hw_protect) {
        helper();
        return;
    }
    std::vector<ColdArmEntry> slow;
    const auto slow_if = [&](auto encode, u8 reg) {
        slow.push_back(ColdArmEntry{m_code_buf.size(),
            [encode, reg](i32 disp) { return encode(reg, disp); }});
        emit(0);
    };
    // Direct (direct_access.hpp): the atomic itself is refused on every page
    // that needs software handling, and when it crosses 16 bytes; inside them
    // it is one atomic access at any alignment (FEAT_LSE2).
    const bool direct = direct_access_possible() && direct_access_base(addr);
    const u8 at = direct ? addr : u8{17};
    if (!direct) {
        const u32 address_bits = m_cfg.linear64_address_bits;
        // Zero when the address is aligned and inside the window: the rotate
        // brings its low bits up beside those above the window.
        if (size != 0) emit(arm64::ror_x_imm(17, addr, size));
        emit(arm64::lsr_x_imm(17, size != 0 ? 17 : addr, address_bits - size));
        slow_if([](u8 r, i32 d) { return arm64::cbnz_x(r, d); }, 17);
        emit(arm64::ubfx_x(16, addr, kLinearHostPageShift,
                           address_bits - kLinearHostPageShift));
        emit(arm64::ldrb_reg(16, REG_LINEAR64_CHECK_MAP, 16));
        slow_if([](u8 r, i32 d) { return arm64::cbnz_w(r, d); }, 16);
    }
    // The reader side of the LockPrefixGuard protocol (lock_prefix.hpp).
    emit(arm64::ldr_x_uoff(16, REG_JIT_CTX,
                           JIT_CTX_OFF_LOCK_READER_ACTIVE >> 3));
    slow_if([](u8 r, i32 d) { return arm64::cbz_x(r, d); }, 16);
    emit(arm64::movz_w(17, 1));
    emit(arm64::stlr_w(17, 16));
    emit(arm64::ldr_x_uoff(17, REG_JIT_CTX,
                           JIT_CTX_OFF_LOCK_PREFIX_WRITERS >> 3));
    emit(arm64::ldar_w(17, 17));
    const usize to_standdown = m_code_buf.size();
    emit(0);  // CBNZ W17, standdown
    if (!direct) emit(arm64::add_x(17, REG_LINEAR_BASE, addr));
    if (cas) {
        emit(arm64::mov_x(4, expected));
        emit(arm64::casal(size, 4, src, at));
        emit(arm64::mov_x(o.dst, 4));
    } else {
        const arm64::LseOp op = kind == ir::AtomicKind::Add ? arm64::LseOp::Add
                              : kind == ir::AtomicKind::Clr ? arm64::LseOp::Clr
                              : kind == ir::AtomicKind::Set ? arm64::LseOp::Set
                              : kind == ir::AtomicKind::Eor ? arm64::LseOp::Eor
                                                            : arm64::LseOp::Swp;
        emit(arm64::lse_al(op, size, src, o.dst, at));
    }
    emit(arm64::stlr_w(31, 16));
    // Its own arm: a writer in flight, whose reader slot must be cleared
    // before the helper queues behind it.
    defer_cold_arm(std::move(slow), helper, /*semantic_helper=*/false);
    defer_cold_arm({ColdArmEntry{to_standdown,
                        [](i32 disp) { return arm64::cbnz_w(17, disp); }}},
                   [this, helper]() {
                       emit(arm64::stlr_w(31, 16));
                       helper();
                   }, /*semantic_helper=*/false);
}

void JitCompiler::ir_snap_emit_flags_image(IrSnapshotOp& o) {
    emit(arm64::mov_x(0, REG_CPU_STATE));
    emit_host_addr_imm64(16, static_cast<i64>(
        reinterpret_cast<uintptr_t>(&jit_ir_flags_image)));
    emit_helper_blr();
    if (o.dst != 0) emit(arm64::mov_x(o.dst, 0));
}

void JitCompiler::ir_snap_emit_flags_install(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    emit(arm64::mov_x(1, o.source(0)));
    emit_mov_imm32(2, static_cast<u32>(in.operands[1].payload));
    emit(arm64::mov_x(0, REG_CPU_STATE));
    emit_host_addr_imm64(16, static_cast<i64>(
        reinterpret_cast<uintptr_t>(&jit_ir_flags_install)));
    emit_helper_blr();
}

void JitCompiler::ir_snap_emit_eval_cc(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // Off the producer's S-form claim when it survived to here
    // (assign_nzcv_residency): one CSET, or nothing at all
    // when the only reader is this instruction's Select,
    // which then CSELs on the condition itself.
    const u8 cc = static_cast<u8>(in.operands[1].payload);
    if (const int arm = fused_arm_cond(o.nzcv_before, cc, KindGuarded{});
        arm >= 0) {
        s.fused_select_cc[in.result] = static_cast<i8>(arm);
        const bool via_c = s.carry_only[in.result] &&
                           (arm == kArmCs || arm == kArmCc);
        if (!s.select_only[in.result] && !via_c)
            emit(arm64::cset_w(o.dst, static_cast<u8>(arm)));
        m_flags.nzcv = o.nzcv_before;   // CSET reads, never writes
        return;
    }
    if (s.pstate_flags[in.operands[0].as_value()]) {
        std::fprintf(stderr,
                     "[ir] FATAL: a PSTATE-only flag definition's "
                     "reader found no live claim; block 0x%llx op %zu\n",
                     static_cast<unsigned long long>(s.ir_block.entry_rip),
                     o.at);
        std::abort();
    }
    // Leaves 0 or 1 in W0, and may BLR the condition helper --
    // which is why this op ends a segment.
    ir_snap_settle_owed_record(s);
    ir_snap_predict_lazy_kind(s, o.at);
    ir_snap_xmm_lazy_condition(s, cc);
    m_flags.static_lazy_kind = kLazyKindUnknown;
    if (o.dst != 0) emit(arm64::mov_w(o.dst, 0));
}

void JitCompiler::ir_snap_emit_set_cf_of(IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // `CpuState::write_cf_only`, emitted: the overlay byte AND
    // the RFLAGS bit, leaving the pending lazy record intact so
    // ZF/SF/PF/AF still materialize from it. A later full-flag
    // writer calls `set_flag_op`, which clears the overlays.
    const bool carry = in.op == ir::Op::SetCf;
    static_assert(FLAG_CF == 1u && FLAG_OF == (1u << 11));
    const u8 lsb = carry ? 0 : 11;
    const usize skip = m_code_buf.size();
    if (in.operand_count == 2) emit(0);  // CBZ Wcount, over the write
    // UBFX Wd, Wn, #0, #1 -- isolate bit 0, so a caller may
    // hand over any value whose low bit is the flag.
    emit(arm64::ubfx_w(REG_SCRATCH4, o.source(0), 0, 1));
    const u32 rflags = cpu_rflags_offset();
    emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags >> 3));
    emit(arm64::bfi_x(REG_SCRATCH3, REG_SCRATCH4, lsb, 1));
    emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags >> 3));
    emit(arm64::add_w_imm(REG_SCRATCH4, REG_SCRATCH4, 1));
    emit(arm64::strb_uoff(REG_SCRATCH4, REG_CPU_STATE,
                          carry ? cf_overlay_offset()
                                : of_overlay_offset()));
    if (in.operand_count == 2) {
        m_code_buf[skip] = arm64::cbz_w(o.source(1),
            static_cast<i32>(m_code_buf.size() - skip) * 4);
    }
    // Every instruction above is a non-S form, so host NZCV
    // still holds the flags of the definition that claimed it --
    // but they are no longer the guest's: the overlay has just
    // replaced CF (or OF). A claim says "the guest's flags are
    // in host NZCV", which a later reader in this block would
    // take at its word and branch on the superseded carry
    // (`add; rcl; jae`: RCL's own carry read makes the claim,
    // then RCL overwrites the carry). The claim ends here; a
    // reader after this evaluates the record with its overlays.
    // assign_nzcv_residency already treats SetCf/SetOf as
    // clobbering for the reader it is deciding about.
    m_flags.nzcv = NzcvState::None;
}

void JitCompiler::ir_snap_emit_add_carry(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    // ARM ADC adds C; SBC subtracts NOT C (Rn + NOT Rm + C). So
    // ADC needs C == CF and SBC needs C == NOT CF. A fused CS
    // condition left C == CF, a fused CC one C == NOT CF.
    const bool sub = in.op == ir::Op::SubBorrow;
    const ir::ValueId cf = in.operands[2].as_value();
    const int arm = s.fused_select_cc[cf];
    // Fused by the op right before this one, so nothing between
    // has touched PSTATE (a CSET only reads it).
    const bool adjacent = o.at > 0 &&
        s.ir_block.insts[o.at - 1].op == ir::Op::EvalCc &&
        s.ir_block.insts[o.at - 1].result == cf;
    if (adjacent && (arm == kArmCs || arm == kArmCc)) {
        if ((arm == kArmCs) == sub) emit(arm64::cfinv());
    } else if (sub) {
        emit(arm64::subs_w(31, 31, o.source(2)));      // C = (0 >= cf)
    } else {
        emit(arm64::subs_w_imm(31, o.source(2), 1));   // C = (cf >= 1)
    }
    emit(sub ? arm64::sbcs_w(o.dst, o.source(0), o.source(1))
             : arm64::adcs_w(o.dst, o.source(0), o.source(1)));
    const ir::NzcvKind kind = s.claim_kind(in);
    if (kind == (sub ? ir::NzcvKind::Sub : ir::NzcvKind::Add))
        m_flags.nzcv = static_cast<NzcvState>(kind);
}

/// Install a whole set of arithmetic flags held at their EFLAGS positions
/// (IrBuilder::def_flags_image).
void JitCompiler::ir_snap_emit_def_flags_image(IrSnapshotOp& o) {
    const u32 rflags = cpu_rflags_offset() >> 3;
    emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags));
    emit(arm64::movz_w(REG_SCRATCH4, FLAG_CF | FLAG_PF | FLAG_AF | FLAG_ZF |
                                         FLAG_SF | FLAG_OF));
    emit(arm64::bic_x(REG_SCRATCH3, REG_SCRATCH3, REG_SCRATCH4));
    emit(arm64::orr_x(REG_SCRATCH3, REG_SCRATCH3, o.source(0)));
    emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags));
    static_assert(static_cast<u8>(CpuState::FlagOp::None) == 0);
    emit(arm64::strb_uoff(31, REG_CPU_STATE, flag_op_offset()));
    note_lazy_kind_publish(CpuState::FlagOp::None);
    emit_clear_cf_overlay();
}

/// CF of a 64-bit shift by CL, for a masked count known to be nonzero: the
/// last bit shifted out of the original (Intel SDM Vol. 2 SAL/SAR/SHL/SHR).
/// The record has no room for a count, so CF goes through its overlay; the
/// record's own rule gives OF its count-of-1 value from the original.
void JitCompiler::ir_snap_emit_shift64_cl_carry(CpuState::FlagOp record,
                                                u8 original, u8 count) {
    if (record == CpuState::FlagOp::Shl64)
        emit(arm64::neg_w(REG_SCRATCH4, count));
    else
        emit(arm64::sub_w_imm(REG_SCRATCH4, count, 1));
    emit(arm64::lsrv_x(REG_SCRATCH4, original, REG_SCRATCH4));
    emit(arm64::ubfx_w(REG_SCRATCH4, REG_SCRATCH4, 0, 1));
    const u32 rflags = cpu_rflags_offset() >> 3;
    emit(arm64::ldr_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags));
    emit(arm64::bfi_x(REG_SCRATCH3, REG_SCRATCH4, 0, 1));
    emit(arm64::str_x_uoff(REG_SCRATCH3, REG_CPU_STATE, rflags));
    emit(arm64::add_w_imm(REG_SCRATCH4, REG_SCRATCH4, 1));
    emit(arm64::strb_uoff(REG_SCRATCH4, REG_CPU_STATE, cf_overlay_offset()));
}

void JitCompiler::ir_snap_emit_def_flags(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    s.owed_recipe = 0;   // this definition replaces the one that owed it
    if (in.is_vector_compare()) {
        ir_snap_emit_vector_flags(s, o);
        return;
    }
    if (in.flags.repr == ir::FlagRepr::Dead) return;
    if (in.flags.repr == ir::FlagRepr::ByRecipe) {
        ir_snap_store_recipe_operands(s, o);
        return;
    }
    if (in.flags.repr == ir::FlagRepr::InRflags) {
        ir_snap_emit_def_flags_image(o);
        return;
    }
    if (in.flags.repr == ir::FlagRepr::InPstate) {
        // No record: PSTATE is the only home, so the producer's
        // claim must be the one this definition names.
        if (o.nzcv_before != static_cast<NzcvState>(in.flags.nzcv)) {
            std::fprintf(stderr,
                         "[ir] FATAL: PSTATE-only flag definition "
                         "without its producer's claim; block "
                         "0x%llx op %zu\n",
                         static_cast<unsigned long long>(s.ir_block.entry_rip),
                         o.at);
            std::abort();
        }
        m_flags.nzcv = o.nzcv_before;
        return;
    }
    m_omit_lazy_current = false;
    m_omit_lazy_keep_overlay = false;
    // A CF-merge edge is ALSO a third value operand; the two
    // are told apart by its type, `Flags` versus the count's
    // `I8`. Getting that wrong publishes a rotate's count as
    // an inherited carry.
    if (in.operand_count == 3 &&
        in.operands[2].kind == ir::OperandKind::Value &&
        in.operands[2].type == ir::Type::I8) {
        // A by-CL shift. Intel SDM Vol. 2: a masked count of
        // ZERO modifies no flags at all, and with a runtime
        // count that is a runtime decision -- so the skip is
        // emitted here. The IR has no in-instruction control
        // flow, and the result needs no skip: a shift by zero
        // already leaves the destination alone.
        const u8 count = o.source(2);
        const usize skip = m_code_buf.size();
        emit(0);
        if (in.operands[0].type == ir::Type::I64) {
            emit_set_lazy_flags64(in.flags.record, o.source(0), o.source(1));
            ir_snap_emit_shift64_cl_carry(in.flags.record, o.source(0), count);
        } else {
            emit_set_shift_lazy_flags(in.flags.record, o.source(0),
                                      count, o.source(1));
        }
        m_code_buf[skip] = arm64::cbz_w(count,
            static_cast<i32>(m_code_buf.size() - skip) * 4);
        return;
    }
    if (in.flags.shift_count != 0) {
        // `flag_dst` is `(count << 32) | result`, so this needs
        // THREE inputs. Same primitive the stencil path uses,
        // so the two tiers cannot disagree about the packing.
        emit_mov_imm32(REG_SCRATCH4, in.flags.shift_count);
        emit_set_shift_lazy_flags(in.flags.record, o.source(0),
                                  REG_SCRATCH4, o.source(1));
    } else if (in.operand_count == 3 &&
               in.operands[1].type == ir::Type::I64) {
        // Inc64/Dec64: flag_src carries only the incoming CF at
        // bit 32 (a 64-bit original has no room beside it; the
        // materializer derives it from the result), flag_dst
        // the full 64-bit result -- the stencil x64 record.
        // emit_set_lazy_flags_preserve_cf is the 32-bit packer
        // and would truncate the result.
        emit(arm64::lsl_x_imm(REG_SCRATCH4, REG_CALL_TMP, 32));
        emit_set_lazy_flags64(in.flags.record, REG_SCRATCH4,
                              o.source(1));
    } else if (in.operand_count == 3) {
        emit(arm64::mov_w(REG_SCRATCH4, o.source(0)));
        emit_set_lazy_flags_preserve_cf(in.flags.record, REG_SCRATCH4,
                                       o.source(1), REG_CALL_TMP);
    } else if (const u8 src = o.src_imm ? u8{31} : o.source(0);
               (in.flags.exit_deferred || in.flags.link_miss_only) &&
               (o.src_imm || ir_snap_exit_record_operand_safe(s, in, 0)) &&
               ir_snap_exit_record_operand_safe(s, in, 1) &&
               // An exit's stub publishes before emit_update_rip takes X0. A
               // link-miss-only record leaves through a direct JMP/Jcc,
               // which moves an X0 operand out of emit_update_rip's way
               // (relocate_x0_operand). Nothing between writes X0
               // (ir_snap_guard_pending_record publishes before any op
               // other than a register commit).
               (in.flags.exit_deferred || ir_jcc_link_miss_on() ||
                (src != REG_SCRATCH0 && o.source(1) != REG_SCRATCH0)) &&
               src != 17 && o.source(1) != 17) {
        s.pending_record = IrSnapshotDeferredRecord{
            true, in.flags.record, src, o.source(1),
            in.operands[0].type == ir::Type::I64, o.src_imm, o.src_imm_bits,
            in.result, in.flags.link_miss_only && !in.flags.exit_deferred};
    } else if (o.src_imm) {
        emit_lazy_flag_store_raw(in.flags.record, 31, o.source(1),
                                 in.operands[0].type == ir::Type::I64,
                                 &o.src_imm_bits);
    } else if (in.operands[0].type == ir::Type::I64)
        emit_set_lazy_flags64(in.flags.record, o.source(0), o.source(1));
    else emit_set_lazy_flags(in.flags.record, o.source(0), o.source(1));
    // The record store is MOVs and STRs, so the producer's
    // S-form claim (resident_kind) is still what PSTATE holds.
    // That includes a CF merge's (LSL/ORR/MOV/STR).
    if (in.flags.shift_count == 0 &&
        (in.operand_count == 2 || ir_is_cf_merge(in)) &&
        in.flags.nzcv != ir::NzcvKind::None &&
        in.flags.nzcv != ir::NzcvKind::NzOnly &&
        o.nzcv_before == static_cast<NzcvState>(in.flags.nzcv)) {
        m_flags.nzcv = o.nzcv_before;
    }
    if (o.nzcv_before == NzcvState::NzOnly && in.operand_count == 2 &&
        in.operands[1].kind == ir::OperandKind::Value &&
        s.selftest_and[in.operands[1].as_value()]) {
        m_flags.nzcv = o.nzcv_before;
    }
    // A residency claim costs a TST, and only a branch that can
    // actually use it pays that back -- an unconsumed claim
    // taxes every following memory op with an NZCV spill. So it
    // is materialized only when the block really ends in a Jcc
    // this kind can fuse.
    if (in.flags.nzcv == ir::NzcvKind::NzOnly &&
        in.operand_count >= 2 &&
        !s.ir_block.insts.empty() &&
        s.ir_block.insts.back().op == ir::Op::Jcc &&
        fused_arm_cond(NzcvState::NzOnly,
                       s.ir_block.insts.back().branch.cond,
                       KindGuarded{}) >= 0) {
        emit(arm64::ands_x(31, o.source(1), o.source(1)));
        m_flags.nzcv = NzcvState::NzOnly;
    }
}

void JitCompiler::ir_snap_emit_gpr_write(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    const ir::Type write_type = in.operands[0].type;
    if (write_type == ir::Type::I8 || write_type == ir::Type::I16) {
        // A PARTIAL write merges the field and leaves the rest
        // of the architectural register alone. Through the
        // shared primitive, never a bare BFI at the pin: that
        // primitive owns the invalidation a register write
        // implies, and open-coding the insert skipped it once
        // already (a stale ESP-frame cache and a host SIGSEGV).
        emit_merge_gpr_narrow(
            o.source(1),
            ir::architectural_gpr(write_type, in.operands[0].reg_index),
            ir::subregister_lsb(write_type, in.operands[0].reg_index),
            write_type == ir::Type::I8 ? 8 : 16);
        return;
    }
    // Intel SDM Vol. 1 3.4.1.1: W-width writes zero the high
    // half, including CpuState-resident (unpinned) registers.
    if (write_type == ir::Type::I64) {
        emit_store_gpr64(o.source(1), in.operands[0].reg_index);
    } else if (s.ir_block.is_64bit &&
               o.source(1) == pinned_gpr64(in.operands[0].reg_index)) {
        // The value is this register's own low half, still in
        // its pin (a read homed there: `mov eax, eax`,
        // `shl ecx, 0`). emit_store_gpr32 drops a self-move,
        // which would keep bits 63:32 the write must clear --
        // unless the value was COMPUTED into the pin
        // (commit_pin) by a W-form op, which already did.
        const u8 pin = o.source(1);
        if (s.plan.commit_pin[in.operands[1].as_value()] != pin)
            emit(arm64::mov_w(pin, pin));
    } else {
        emit_store_gpr32(o.source(1), in.operands[0].reg_index);
    }
}

/// The per-op lowering: a thin dispatch to one function per case group.
void JitCompiler::ir_snap_lower_op(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (ir::is_vector_op(in.op)) {
        ir_snap_emit_vector_op(s, o);
        return;
    }
    switch (in.op) {
    case ir::Op::FlagsIn:
        m_flags.nzcv = o.nzcv_before;
        break;
    case ir::Op::Jmp:
        ir_snap_emit_jmp(s, o);
        break;
    case ir::Op::JmpIndirect:
        ir_snap_emit_jmp_indirect(s, o);
        break;
    case ir::Op::CondExit:
        ir_snap_emit_cond_exit(s, o);
        break;
    case ir::Op::Join:   // bound before its instruction's first word
        break;
    case ir::Op::Jcc:
        ir_snap_emit_jcc(s, o);
        break;
    case ir::Op::Const:
        if (ir_snap_emit_const_bitmask(o.dst, static_cast<u64>(in.operands[0].payload), o.wide)) break;
        if (o.wide) emit_mov_imm64(o.dst, static_cast<i64>(in.operands[0].payload));
        else emit_mov_imm32(o.dst, static_cast<u32>(in.operands[0].payload));
        break;
    case ir::Op::GprRead:
        ir_snap_emit_gpr_read(s, o);
        break;
    case ir::Op::Lea:
        ir_snap_emit_lea(o);
        break;
    case ir::Op::Trunc:
        // Keep the low bits. A W-form move already drops bits
        // 63:32; below that the field has to be masked, because a
        // narrow consumer reads the value as a whole.
        if (in.type == ir::Type::I8) emit(arm64::uxtb_w(o.dst, o.source(0)));
        else if (in.type == ir::Type::I16) emit(arm64::uxth_w(o.dst, o.source(0)));
        else emit(arm64::mov_w(o.dst, o.source(0)));
        break;
    case ir::Op::Zext:
        ir_snap_emit_zext(s, o);
        break;
    case ir::Op::Sext:
        ir_snap_emit_sext(o);
        break;
    case ir::Op::CtxLoad:
        emit(arm64::ldr_x_uoff(o.dst, REG_JIT_CTX,
            static_cast<u32>(in.operands[0].payload) >> 3));
        break;
    case ir::Op::SegBase:
        if (o.wide) emit(arm64::ldr_x_uoff(o.dst, REG_CPU_STATE,
            seg_base_offset(static_cast<SegReg>(in.operands[0].payload)) >> 3));
        else emit(arm64::ldr_w_uoff(o.dst, REG_CPU_STATE,
            seg_base_offset(static_cast<SegReg>(in.operands[0].payload)) >> 2));
        break;
    case ir::Op::Load:
        ir_snap_emit_load(s, o);
        break;
    case ir::Op::Store:
        ir_snap_emit_store(s, o);
        break;
    case ir::Op::Add:
        ir_snap_emit_add(s, o);
        break;
    case ir::Op::Sub:
        ir_snap_emit_sub(s, o);
        break;
    case ir::Op::And:
        ir_snap_emit_and(s, o);
        break;
    case ir::Op::Or:
        if (o.imm1_logical) {
            if (o.dst != 31)
                emit(logical_imm_insn(0x32, o.wide, o.dst, o.source(0),
                                      o.imm1_logical_bits));
            break;
        }
        emit(o.wide ? arm64::orr_x(o.dst, o.source(0), o.source(1))
                  : arm64::orr_w(o.dst, o.source(0), o.source(1))); break;
    case ir::Op::Xor:
        if (o.imm1_logical) {
            if (o.dst != 31)
                emit(logical_imm_insn(0x52, o.wide, o.dst, o.source(0),
                                      o.imm1_logical_bits));
            break;
        }
        emit(o.wide ? arm64::eor_x(o.dst, o.source(0), o.source(1))
                  : arm64::eor_w(o.dst, o.source(0), o.source(1))); break;
    case ir::Op::Shl:
    case ir::Op::Shr:
    case ir::Op::Sar:
        ir_snap_emit_shift(o);
        break;
    case ir::Op::Mul:
        emit(arm64::mul_x(o.dst, o.source(0), o.source(1)));
        break;
    case ir::Op::SMulH:
        emit(arm64::smulh(o.dst, o.source(0), o.source(1)));
        break;
    case ir::Op::UMulH:
        emit(arm64::umulh(o.dst, o.source(0), o.source(1)));
        break;
    case ir::Op::Clz:
    case ir::Op::Ctz:
    case ir::Op::Popcnt:
    case ir::Op::Bswap:
        ir_snap_emit_count_bits(o);
        break;
    case ir::Op::AtomicRmw:
        ir_snap_emit_atomic_rmw(o);
        break;
    case ir::Op::Rol:
    case ir::Op::Ror:
        ir_snap_emit_rotate(o);
        break;
    case ir::Op::Select:
        ir_snap_emit_select(s, o);
        break;
    case ir::Op::Divide:
        ir_snap_emit_divide(o);
        break;
    case ir::Op::SegSelector:
        // LDRH zero-extends into the whole X register, which is
        // exactly what a 64-bit slot receives.
        emit(arm64::ldrh_uoff(
            o.dst, REG_CPU_STATE,
            seg_selector_offset(static_cast<SegReg>(
                in.operands[0].payload)) >> 1));
        break;
    case ir::Op::FlagsImage:
        ir_snap_emit_flags_image(o);
        break;
    case ir::Op::FlagsInstall:
        ir_snap_emit_flags_install(o);
        break;
    case ir::Op::EvalCc:
        ir_snap_emit_eval_cc(s, o);
        break;
    case ir::Op::SetCf:
    case ir::Op::SetOf:
        ir_snap_emit_set_cf_of(o);
        break;
    case ir::Op::AddCarry:
    case ir::Op::SubBorrow:
        ir_snap_emit_add_carry(s, o);
        break;
    case ir::Op::Not:
        emit(o.wide ? arm64::mvn_x(o.dst, o.source(0)) : arm64::mvn_w(o.dst, o.source(0)));
        break;
    case ir::Op::Neg:
        emit(o.wide ? arm64::sub_x(o.dst, 31, o.source(0)) : arm64::sub_w(o.dst, 31, o.source(0)));
        break;
    case ir::Op::DefFlags:
        ir_snap_emit_def_flags(s, o);
        break;
    case ir::Op::GprWrite:
        ir_snap_emit_gpr_write(s, o);
        break;
    default: break; // excluded before emission
    }
}

/// After a GprWrite's lowering: keep the claim, and update written-register
/// forwarding for the committed guest register.
void JitCompiler::ir_snap_finish_gpr_write(IrSnapshotEmitState& s, IrSnapshotOp& o) {
    const ir::Inst& in = o.in;
    if (in.op == ir::Op::GprWrite) {
        // A guest register commit is a MOV, a BFI or a STR to the
        // context -- never an S-form and never a call -- so it does
        // not disturb a residency claim the flag definition before
        // it made. (A scalar Store keeps its claim in its own case.)
        m_flags.nzcv = o.nzcv_before;
        if (s.ir_block.is_64bit) {
            const ir::Type wt = in.operands[0].type;
            const u8 guest = ir::architectural_gpr(wt, in.operands[0].reg_index);
            if (guest < 16) {
                s.written[guest].host = 0xFF;
                const u8 pin = pinned_gpr64(guest);
                if (pin != 0xFF) {
                    // The pin changed: whatever was forwarded from it
                    // is no longer there.
                    s.forget_host(pin);
                } else if ((wt == ir::Type::I32 || wt == ir::Type::I64) &&
                           in.operands[1].kind == ir::OperandKind::Value) {
                    const u8 src = o.source(1);
                    if (src != 31 && ir_snap_forwardable_host(src)) {
                        s.written[guest] = IrSnapshotEmitState::WrittenReg{
                            src, wt == ir::Type::I64, s.plan.seg_out[o.at]};
                    }
                }
            }
        }
    }
}

/// Lower one IR op of the guest instruction at `rip`.
void JitCompiler::ir_snap_emit_op(IrSnapshotEmitState& s, const ir::Inst& in,
                                  usize at, u64 rip, u32 recorded) {
    const bool wide = in.type == ir::Type::I64;
    IrSnapshotOp o(in, s.loc, wide, at, rip, recorded);
    ir_snap_guard_pending_record(s, o);
    if (in.defines_value() && in.type != ir::Type::Flags &&
        s.bind_zero[in.result]) {
        s.loc[in.result] = 31;   // WZR/XZR, materialized by nobody
        return;
    }
    if (in.defines_value() && in.type != ir::Type::Flags &&
        (s.plan.pin_home[in.result] != 0xFF || s.plan.remat_kind[in.result] != 0)) {
        // No definition site: the pin already holds it, or every
        // use recomputes it.
        return;
    }
    ir_snap_select_imm12(s, o);
    // A definition the demand pass killed publishes nothing, so its
    // operands are never read: materializing them would be a dead
    // MOVZ (or reload) per eliminated flag record.
    // Not an FP compare: that still runs, for MXCSR's sticky flags, and so
    // still destroys host NZCV.
    o.emits_nothing = in.op == ir::Op::DefFlags &&
                      (in.flags.repr == ir::FlagRepr::Dead ||
                       in.flags.repr == ir::FlagRepr::InPstate) &&
                      (!in.is_vector_compare() || in.vec_fn == ir::VecFn::PTest);
    ir_snap_place_operands(s, o);
    ir_snap_place_result(s, o);
    // Host NZCV is invalidated by DEFAULT and re-claimed only by
    // the op that publishes it. An op that provably leaves PSTATE
    // alone restores this; anything that can emit an S-form, a
    // bounds-check SUBS or a helper BLR must not. Defaulting the
    // other way is how a fused branch reads a condition some
    // intervening lowering already destroyed.
    o.nzcv_before = m_flags.nzcv;
    m_flags.nzcv = NzcvState::None;
    const IrXmmAccessMark access = ir_snap_xmm_before_op(s, o);
    ir_snap_lower_op(s, o);
    ir_snap_xmm_after_op(s, o, access);
    ir_snap_finish_gpr_write(s, o);
    // The other lowerings here that never set host flags and never
    // call a helper keep a live claim too -- the address and
    // operand arithmetic between a compare and its branch. This
    // list is what makes assign_nzcv_residency's "does not
    // clobber" true in emitted code; anything not on it resets the
    // claim, which only ever costs a fusion.
    if (m_flags.nzcv == NzcvState::None && !o.flags_written) {
        switch (in.op) {
        case ir::Op::Const: case ir::Op::GprRead: case ir::Op::Lea:
        case ir::Op::Trunc: case ir::Op::Zext: case ir::Op::Sext:
        case ir::Op::SegBase: case ir::Op::CtxLoad:
        case ir::Op::Add: case ir::Op::Sub: case ir::Op::And:
        case ir::Op::Or: case ir::Op::Xor:
        case ir::Op::Not: case ir::Op::Neg:
        case ir::Op::Shl: case ir::Op::Shr: case ir::Op::Sar:
        case ir::Op::Rol: case ir::Op::Ror:
        case ir::Op::Mul: case ir::Op::SMulH: case ir::Op::UMulH:
        case ir::Op::Clz: case ir::Op::Ctz: case ir::Op::Popcnt:
        case ir::Op::Bswap:
            m_flags.nzcv = o.nzcv_before;
            break;
        case ir::Op::DefFlags:
            if (o.emits_nothing) m_flags.nzcv = o.nzcv_before;
            break;
        default:
            if (ir::is_vector_op(in.op)) m_flags.nzcv = o.nzcv_before;
            break;
        }
    }
    if (in.defines_value() && in.type != ir::Type::Flags &&
        in.type != ir::Type::V128 && s.plan.needs_backing[in.result]) {
        ir_snap_spill_base();
        emit(arm64::str_x_uoff(o.dst, REG_SCRATCH3, s.plan.spill_slot[in.result] * 2));
    }
}

/// Lower guest instruction `index`: its IR ops start at `op`; both `op` and
/// `rip` are advanced past it.
void JitCompiler::ir_snap_emit_instruction(IrSnapshotEmitState& s,
                                           const BasicBlock& block, u32 index,
                                           usize& op, u64& rip) {
    m_current_insn_index = index;
    m_diagnostic_instruction_rip = rip;
    const auto& instr = block.instructions[index];
    m_diagnostic_instruction_len = instr.length;
    if (op < s.ir_block.insts.size() && s.ir_block.insts[op].op == ir::Op::Join)
        ir_snap_bind_join(s, rip);
    const u32 arm_before = static_cast<u32>(m_code_buf.size());
    const u32 recorded = m_insn_pos_count;
    if (recorded < kMaxInsnArmPos) {
        m_insn_rips[recorded] = rip;
        m_insn_arm_pos[m_insn_pos_count++] = arm_before;
    }
    ir_snap_xmm_begin_instruction(s, op, rip, recorded);
    // Helpers that raise report the already-published guest RIP; do
    // this before any address/value enters X0-X2. Not for a long-mode
    // Load/Store/AtomicRmw: as on the stencil x64 path, its cold memory and
    // alignment stubs publish this instruction's RIP themselves
    // (emit_flush_cold_mem_stubs / emit_flush_cold_align_checks find it
    // through m_insn_arm_pos/end), and a hardware fault recovers it
    // from the published host-PC map. Publishing it on the hot path
    // cost four instructions and a store per memory instruction.
    for (usize scan = op; scan < s.ir_block.insts.size() &&
         s.ir_block.insts[scan].guest_rip == rip; ++scan) {
        const ir::Inst& site = s.ir_block.insts[scan];
        if (!site.may_fault) continue;
        if (s.ir_block.is_64bit &&
            (site.op == ir::Op::Load || site.op == ir::Op::Store ||
             site.op == ir::Op::AtomicRmw)) {
            continue;
        }
        emit_update_rip(rip);
        break;
    }
    // INC/DEC preserve CF (Intel SDM Vol. 2A): capture it into X21
    // at the start of the instruction, before any of its values is
    // live (the planner ends a segment here). The helper clobbers
    // X0-X4 and NZCV.
    for (usize scan = op; scan < s.ir_block.insts.size() &&
         s.ir_block.insts[scan].guest_rip == rip; ++scan) {
        if (!ir_is_cf_merge(s.ir_block.insts[scan])) continue;
        // A live claim is the flags of the definition the merge inherits from,
        // overlays included: a published record cleared them, and a partial
        // writer after it ended the claim. One CSET takes its carry.
        const NzcvState claim = m_flags.nzcv;
        if (claim == NzcvState::Sub || claim == NzcvState::Sub8 ||
            claim == NzcvState::Add || claim == NzcvState::And) {
            if (claim == NzcvState::And) emit(arm64::movz_w(REG_CALL_TMP, 0));
            else emit(arm64::cset_w(REG_CALL_TMP, claim == NzcvState::Add ? arm64::CS
                                                                          : arm64::CC));
            m_flags.nzcv = NzcvState::None;
            break;
        }
        ir_snap_settle_owed_record(s);
        const CarrySource saved = m_flags.incoming_carry_source;
        const NzcvState saved_nzcv = m_flags.incoming_nzcv;
        m_flags.incoming_carry_source =
            in_block_carry_source(s.ir_block, scan);
        // A live claim here is the latest definition's -- the one the
        // merge inherits from: a published definition without a claim
        // clears it, and only a dead one (which nothing reads) restores
        // an older one.
        m_flags.incoming_nzcv = m_flags.nzcv;
        ir_snap_xmm_store(s, s.xmm_dirty);
        emit_lazy_cf_to_call_tmp();
        ir_snap_xmm_drop(s);   // the capture may have called its helper
        m_flags.incoming_carry_source = saved;
        m_flags.incoming_nzcv = saved_nzcv;
        m_flags.nzcv = NzcvState::None;
        break;
    }
    while (op < s.ir_block.insts.size() && s.ir_block.insts[op].guest_rip == rip) {
        const auto& in = s.ir_block.insts[op++];
        ir_snap_emit_op(s, in, op - 1, rip, recorded);
    }
    if (recorded < kMaxInsnArmPos)
        m_insn_arm_end[recorded] = static_cast<u32>(m_code_buf.size());
    ++m_block_native_insns;
    coverage::record_compiled(instr.opcode, form_key(instr), true, LowerKind::Native);
    if (stats::enabled()) {
        const u32 words = static_cast<u32>(m_code_buf.size()) - arm_before;
        stats::record_insn(instr.opcode, true, true, words);
        m_stats_insns.push_back(stats::InsnSite{
            rip, static_cast<u32>(instr.opcode),
            static_cast<u32>(instr.length), arm_before, words});
    }
    rip += instr.length;
}

#include "ir_arm_template.inc"

void JitCompiler::ir_emit_snapshot_block(const BasicBlock& block) {
    // The stencil loop classifies each individual access. Its final EA
    // and MOVNT hints are not proofs about any IR operation. In particular
    // a leading V128 access bypasses the scalar EA setup, so inheriting
    // either hint can drop DMB ISH and make stored words depend on history.
    m_last_ea_stack = false;
    m_vec_nontemporal = false;
    m_vec_store_splits = false;
    const ir::IrBlock& ir_block = m_ir_block;
    m_link_miss_flags.armed = false;

    // Snapshot scalar inputs into scratch registers before committing any
    // pin. This preserves the original source for aliased ADD rax,rax and
    // CMP/TEST flag records. `ir_plan_snapshot_block` already decided,
    // at Seam A and under the final pin ABI, where every value lives.
    m_flags.nzcv = NzcvState::None;
    m_flags.pending_carry_source = CarrySource::Unknown;
    ir_snap_adopt_flag_recovery();
    m_ir_plan.loc.assign(ir_block.next_value, 0xFF);
    m_ir_plan.mat_seg.assign(ir_block.next_value, 0xFFFFFFFFu);
    IrSnapshotEmitState s(ir_block, m_ir_plan);
    plan_stack_window_values(ir_block, block);
    plan_field_values(ir_block);
    s.plan_zero_bindings();
    s.plan_nzcv_residency();
    s.plan_select_fusion();
    s.plan_carry_only_conditions();
    s.plan_self_tests();
    ir_snap_xmm_begin_block(s, block);
    ir_snap_begin_self_loop(s);
    usize op = 0;
    u64 rip = block.start_addr;
    // A prefix ends before the final guest instruction. CALL/RET, link
    // decisions and all cold paths are always emitted for this block.
    u32 index = 0;
    if (m_ir_template_hit && m_ir_template_hit->can_replay(*this)) {
        m_ir_template_hit->replay(*this, s, op, rip);
        index = block.instruction_count - 1;
        ++m_ir_template_hits;
    } else if (m_ir_template_fill && m_ir_template_fill->can_record(*this)) {
        const usize start = m_code_buf.size();
        s.recording = true;
        for (; index + 1 < block.instruction_count; ++index)
            ir_snap_emit_instruction(s, block, index, op, rip);
        s.recording = false;
        m_ir_template_fill->capture(*this, s, block, start, op, rip);
    }
    for (; index < block.instruction_count; ++index) {
        ir_snap_emit_instruction(s, block, index, op, rip);
    }
    if (m_mixed_open_end) {
        // The next segment starts at the next word. A record it redefines
        // before anything can see it (mixed_mark_dead_live_out) is dropped.
        if (!s.pending_record.link_miss) ir_snap_flush_pending_record(s);
        ir_snap_xmm_store(s, s.xmm_dirty);
        ir_snap_xmm_drop(s);
        ir_snap_flush_cold_exits(s);
        return;
    }
    if (!s.ir_block.insts.empty() && ir::is_terminator(s.ir_block.insts.back().op)) {
        ir_snap_flush_cold_exits(s);
        return;
    }
    ir_snap_flush_pending_record(s);
    ir_snap_xmm_store(s, s.xmm_dirty);
    ir_snap_xmm_drop(s);
    emit_update_rip(rip);
    if (!emit_linked_tail_continue(rip)) {
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
    ir_snap_flush_cold_exits(s);
    return;
}

}  // namespace vitreo::cpu::jit
