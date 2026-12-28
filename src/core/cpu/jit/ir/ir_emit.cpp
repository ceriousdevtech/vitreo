// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_emit.cpp
/// @brief Tier 1 ARM64 emission from canonical IR (ADR-0002): the
///        dispatcher and the 32-bit pinned-ABI emitter.
///
/// The overview ("Emission cannot fail", "Register discipline") and the
/// helpers every part shares are in ir_emit_internal.hpp. The other parts
/// are ir_emit_plan.cpp, ir_emit_feasible.cpp, ir_emit_snapshot.cpp and
/// ir_runtime_helpers.cpp.

#include "ir_emit_internal.hpp"

namespace vitreo::cpu::jit {

/// The per-block state the 32-bit emitter's steps share.
struct JitCompiler::Ir32EmitState {
    /// Resolve the recovery plans to ARM registers before lowering, because a
    /// cold store stub emitted mid-instruction has to know whether this
    /// instruction's record was elided. The per-interval descriptors published
    /// to the fault map are filled from the same plans after the loop.
    struct ResolvedPlan {
        u64 first_rip{ir::kInvalidRip};
        u64 last_rip{ir::kInvalidRip};
        StubFlagReplay replay{};
    };

    // Value -> ARM register. Pure scalar blocks allocate scratch across the
    // block; helper/memory blocks restart allocation per instruction. Pins
    // retain their architectural values across RIP boundaries.
    std::vector<u8> loc;
    // Value -> NEON register, and the next free one. A separate pool from the
    // GPR scratch: vectors never compete with integers for a slot, and the
    // pool needs no allocator because vector values are RIP-local like every
    // other value here and no admitted form defines more than three.
    //
    // V0-V3 are safe to take: they are caller-saved, and the feasibility pass
    // has already refused any block where a vector is live across a guest
    // memory access (the only thing here that can call a helper).
    std::vector<u8> vloc;
    u8 vnext = 0;
    IrXmmReadCache xmm_reads;
    u64 current_rip = ir::kInvalidRip;

    std::vector<ResolvedPlan> resolved_plans;

    /// See `ir32_prepare_state`: publish the guest RIP at instruction entry
    /// only on the region-cache path.
    bool region_path = false;

    // Which values may be computed DIRECTLY into a guest pin, keyed by value.
    // 0xFF means "no, use a scratch". Recomputed per guest instruction.
    std::vector<u8> inplace;
    // Which values currently live in a pin because they were read from one.
    std::vector<u8> home_pin;

    // The value parked in `kIrSurvivor` for the current guest instruction.
    ir::ValueId survivor = ir::kInvalidValue;

    // Value -> pool register, filled for each supported allocation range by the same
    // interval scan the feasibility check ran. Round-robin allocation is gone:
    // it could hand two simultaneously live values the same register once the
    // pool was allowed to be reused at all.
    std::vector<u8> pool_reg;
    std::vector<u8> survivor_mask;
    ir::ValueId prev_survivor = ir::kInvalidValue;
    /// Value -> the op of its Lea, which has not been emitted (ir32_defer_lea).
    std::vector<u32> deferred;
    /// The flag record the block's exits store unless they are linked
    /// (ir32_leave_record_to_exits).
    LinkMissFlags link_miss{};
    /// The one that `exit_flags` names and the side exits store
    /// (ir32_leave_record_to_exits).
    LinkMissFlags exit_record{};
    ir::ValueId exit_flags = ir::kInvalidValue;
    /// The taken edges of the CondExits so far, emitted behind the body.
    std::vector<IrSideExit> side_exits;
    /// The guest instruction being emitted.
    const DecodedInstruction* insn = nullptr;

    bool block_pool = false;
};

namespace {

[[nodiscard]] int ir32_access_bytes(const ir::Inst& in) noexcept {
    return in.mem.width == ir::Type::I8 ? 1 : in.mem.width == ir::Type::I16 ? 2 : 4;
}

/// True when the value defined at `d` is the RESULT operand of a flag
/// definition the residency pass marked. Only then is the S-form worth
/// emitting, and only then may the terminator read PSTATE.
bool nzcv_resident_result(const ir::IrBlock& ir_block, usize d) {
    if (!ir_block.insts[d].defines_value()) return false;
    const ir::ValueId v = ir_block.insts[d].result;
    for (const ir::Inst& u : ir_block.insts) {
        if (u.op != ir::Op::DefFlags) continue;
        if (u.flags.nzcv == ir::NzcvKind::None) continue;
        // Operand 1 is `flag_dst`, the result the flags describe.
        if (u.operand_count >= 2 &&
            u.operands[1].kind == ir::OperandKind::Value &&
            u.operands[1].as_value() == v) {
            return true;
        }
    }
    return false;
}

/// Which value in this guest instruction must be parked in the survivor
/// register: one that is live across a memory access and cannot be
/// recomputed. `ir_emit_feasible` has already proved there is at most one.
ir::ValueId plan_survivor(const ir::IrBlock& ir_block,
                          const std::vector<u8>& home_pin, usize begin,
                          usize end) {
    for (usize m = begin; m < end; ++m) {
        const ir::Inst& access = ir_block.insts[m];
        if (access.op != ir::Op::Load && access.op != ir::Op::Store)
            continue;
        for (usize d = begin; d < m; ++d) {
            const ir::Inst& def = ir_block.insts[d];
            if (!def.defines_value() || def.type != ir::Type::I32) continue;
            if (home_pin[def.result] != 0xFF) continue;  // a pin survives
            bool used_after = false;
            for (usize j = m + 1; j < end && !used_after; ++j) {
                for (u32 k = 0; k < ir_block.insts[j].operand_count; ++k) {
                    const ir::Operand& o = ir_block.insts[j].operands[k];
                    if (o.kind == ir::OperandKind::Value &&
                        o.as_value() == def.result) {
                        used_after = true;
                        break;
                    }
                }
            }
            if (!used_after) continue;
            if (rematerializable(ir_block, def.result, home_pin)) continue;
            return def.result;
        }
    }
    return ir::kInvalidValue;
}

}  // namespace

void JitCompiler::ir_emit_block(const BasicBlock& block) {
    if (m_ir_plan.snapshot_path) {
        ir_emit_snapshot_block(block);
        return;
    }

    Ir32EmitState st;
    ir32_prepare_state(st);

    // Walk guest instructions, not IR ops, because every piece of per-
    // instruction bookkeeping below is keyed on the guest instruction and the
    // fault side table requires strictly ascending, non-overlapping host
    // intervals. The IR verifier already guarantees ops form contiguous
    // ascending runs by `guest_rip`, so that requirement is satisfied by
    // construction rather than by care.
    usize op = 0;
    u64 rip = block.start_addr;
    for (u32 i = 0; i < block.instruction_count; ++i) {
        m_diagnostic_instruction_rip = rip;
        const DecodedInstruction& instr = block.instructions[i];
        m_diagnostic_instruction_len = instr.length;
        st.insn = &instr;

        const u32 arm_before = static_cast<u32>(m_code_buf.size());
        const bool recorded = m_insn_pos_count < kMaxInsnArmPos;
        const u32 recorded_index = m_insn_pos_count;
        if (recorded) {
            m_insn_rips[m_insn_pos_count] = rip;
            m_insn_arm_pos[m_insn_pos_count] = arm_before;
            ++m_insn_pos_count;
        }

        const usize range_end = ir32_begin_instruction(st, op, rip);

        for (; op < range_end; ++op) {
            ir32_emit_op(st, op, range_end);
        }

        ir32_commit_instruction(instr, rip, arm_before, recorded,
                                recorded_index);

        rip += instr.length;
    }

    m_ir_stub_replay = StubFlagReplay{};

    ir32_publish_flag_recovery();

    ir32_emit_block_tail(rip);

    for (const IrSideExit& e : st.side_exits) {
        if (m_mixed_active || !m_cont_segs.empty()) m_trace_exits.push_back(e);
        else ir_snap_emit_side_exit(e);
    }
}

/// Everything `ir_emit_block` sets up before its first guest instruction:
/// the NZCV claim reset, the per-value tables, the resolved recovery plans,
/// the RIP-publication policy and, for a pure scalar block, the block-wide
/// pool plan.
void JitCompiler::ir32_prepare_state(Ir32EmitState& st) {
    const ir::IrBlock& ir_block = m_ir_block;

    // Start without a claim about host NZCV. Flag-residency annotations may
    // select S-form ALU lowering below and establish a new claim; inherited
    // compiler state must never authorize a fused branch before that happens.
    m_flags.nzcv = NzcvState::None;
    m_flags.pending_carry_source = CarrySource::Unknown;

    st.loc.assign(ir_block.next_value, 0xFF);
    st.vloc.assign(ir_block.next_value, 0xFF);
    st.vnext = 0;
    [[maybe_unused]] constexpr u8 kVecPool = 4;
    st.current_rip = ir::kInvalidRip;

    for (const ir::FlagRecoveryPlan& plan : ir_block.flag_recovery) {
        if (!plan.active()) continue;
        Ir32EmitState::ResolvedPlan r;
        r.first_rip = plan.first_rip;
        r.last_rip = plan.last_rip;
        r.replay.active = true;
        r.replay.flag_op = plan.flag_op;
        r.replay.recompute = plan.recompute_dst;
        if (plan.src_is_imm) {
            r.replay.src_imm = static_cast<u32>(plan.src_imm);
        } else {
            r.replay.src_reg = pinned_gpr32(plan.src_reg);
        }
        if (plan.dst_is_imm) {
            r.replay.dst_imm = static_cast<u32>(plan.dst_imm);
        } else {
            r.replay.dst_reg = pinned_gpr32(plan.dst_reg);
        }
        st.resolved_plans.push_back(r);
    }

    // Publish the guest RIP before an access, but only where the lowering
    // actually needs it.
    //
    // The two fault paths differ, and the difference is a configuration:
    //
    //  * **Linear** (`VITREO_JIT_LINEAR`, the 32-bit production default) -- a
    //    bad address is a real SIGSEGV on a PROT_NONE page inside the
    //    reservation. The handler recovers the guest RIP from the host-PC side
    //    table this emitter already populates, so publishing would be dead
    //    work on the hot path.
    //  * **Region cache** (`VITREO_JIT_LINEAR=0`) -- the access goes through a
    //    helper that raises via `jit_raise_access_violation`, which
    //    DELIBERATELY does not set RIP: it assumes the caller already did. With
    //    no publication the guest's exception record would carry whatever RIP
    //    the previous memory instruction left behind.
    //
    // The IR says `FaultState::RipAndFlags` on every access, which is a claim
    // that the guest RIP is correct at that point. Honour it in the
    // configuration where nothing else does, rather than letting the claim be
    // true only by accident of the default.
    // Published at INSTRUCTION ENTRY, never at the access itself.
    //
    // `emit_update_rip` leaves the published value in W0 -- it is the same
    // register the linked-tail target travels in. W0 is also the first of this
    // emitter's three scratch registers, so publishing between the address
    // computation and the access overwrites the address with the RIP. That is
    // not a hypothetical: `mov eax,[ecx]` loaded from the block's own code
    // address instead of from ECX, and the value it returned was the encoded
    // instruction bytes read back as data.
    //
    // Publishing at instruction entry is also what the stencil path does for
    // its implicit-memory-operand instructions, and it naturally publishes
    // once for an instruction with two accesses.
    st.region_path = !(m_cfg.linear_jit && m_memory.is_linear());

    st.inplace.assign(ir_block.next_value, 0xFF);
    st.home_pin.assign(ir_block.next_value, 0xFF);

    st.survivor = ir::kInvalidValue;

    st.pool_reg.assign(ir_block.next_value, 0xFF);
    st.survivor_mask.assign(ir_block.next_value, 0);
    st.prev_survivor = ir::kInvalidValue;
    st.deferred.assign(ir_block.next_value, ~0u);

    st.block_pool = ir::scalar_block_allocatable(ir_block);
    if (st.block_pool) {
        for (const auto& in : ir_block.insts) {
            if (in.op == ir::Op::GprRead && in.type == ir::Type::I32 &&
                pinned_gpr32(in.operands[0].reg_index) != 0xFF)
                st.home_pin[in.result] = in.operands[0].reg_index;
        }
        u16 commit_pin_mask = 0;
        for (u8 reg = 0; reg < 16; ++reg)
            if (pinned_gpr32(reg) != 0xFF) commit_pin_mask |= static_cast<u16>(1u << reg);
        (void)plan_pool_registers(ir_block, 0, ir_block.insts.size(), st.home_pin,
                                 st.survivor_mask, &st.pool_reg, commit_pin_mask);
    }
}

u8 JitCompiler::ir32_reg_of(const Ir32EmitState& st,
                            const ir::Operand& operand) {
    return st.loc[operand.as_value()];
}

u8 JitCompiler::ir32_alloc_for(const Ir32EmitState& st, ir::ValueId v) {
    if (v == st.survivor) return kIrSurvivor;
    if (st.inplace[v] != 0xFF) return st.inplace[v];
    if (st.pool_reg[v] != 0xFF) return st.pool_reg[v];
    // Unreachable: `ir_emit_feasible` planned every pool-resident value.
    // Falling back to a fixed register keeps a logic slip contained rather
    // than indexing out of range.
    return kIrScratch[0];
}

// The two rematerializable emitters, factored out because each is emitted
// twice for a stack instruction: once in program order, and again after
// the memory access that clobbered the scratch holding its result.
void JitCompiler::ir32_emit_const_op(u8 dst, const ir::Inst& in) {
    emit_mov_imm32(dst, static_cast<u32>(in.operands[0].payload));
}

void JitCompiler::ir32_emit_lea_op(const Ir32EmitState& st, u8 dst,
                                   const ir::Inst& in) {
    u8 base = st.loc[in.operands[0].as_value()];
    const i64 disp = static_cast<i64>(in.operands[3].payload);
    if (in.operands[1].kind == ir::OperandKind::Value) {
        emit(arm64::add_w_lsl(dst, base, st.loc[in.operands[1].as_value()],
                              scale_shift(in.operands[2].payload)));
        base = dst;
    } else if (disp == 0 && dst != base) {
        emit(arm64::mov_w(dst, base));
    }
    if (disp > 0 && fits_uimm12(static_cast<u64>(disp))) {
        emit(arm64::add_w_imm(dst, base, static_cast<u32>(disp)));
    } else if (disp < 0 && fits_uimm12(static_cast<u64>(-disp))) {
        emit(arm64::sub_w_imm(dst, base, static_cast<u32>(-disp)));
    } else if (disp != 0) {
        // REG_SCRATCH3 is outside the value pool, so materializing here
        // cannot evict a live value.
        emit_mov_imm32(REG_SCRATCH3, static_cast<u32>(disp));
        emit(arm64::add_w(dst, base, REG_SCRATCH3));
    }
}

/// Re-emit, after a memory access, every value the access clobbered that is
/// still needed. See `rematerializable` for why only `Const` and a
/// pin-based `Lea` are eligible.
///
/// This is what makes PUSH expressible: `push eax` must keep ESP-4 alive
/// across the very store that clobbers the scratch holding it, because the
/// SDM requires ESP to be unchanged if that store faults. Recomputing is
/// two instructions; reordering would be a correctness bug and declining
/// would cost every stack instruction.
void JitCompiler::ir32_remat_after_access(const Ir32EmitState& st,
                                          usize access, usize end) {
    const ir::IrBlock& ir_block = m_ir_block;
    for (usize d = 0; d < access; ++d) {
        const ir::Inst& def = ir_block.insts[d];
        if (!def.defines_value() || def.type != ir::Type::I32) continue;
        if (def.guest_rip != ir_block.insts[access].guest_rip) continue;
        const u8 home = st.loc[def.result];
        if (home == 0xFF) continue;
        // A value living in a guest pin survives the access untouched, and
        // so does the one parked in the survivor register.
        if (st.home_pin[def.result] != 0xFF) continue;
        if (def.result == st.survivor) continue;
        bool used_after = false;
        for (usize j = access + 1; j < end && !used_after; ++j) {
            for (u32 k = 0; k < ir_block.insts[j].operand_count; ++k) {
                const ir::Operand& o = ir_block.insts[j].operands[k];
                if (o.kind == ir::OperandKind::Value &&
                    o.as_value() == def.result) {
                    used_after = true;
                    break;
                }
            }
        }
        if (!used_after) continue;
        if (def.op == ir::Op::Const) ir32_emit_const_op(home, def);
        else if (def.op == ir::Op::Lea) ir32_emit_lea_op(st, home, def);
    }
}

/// Decide, for one guest instruction's op range, which results can be
/// computed straight into their destination pin.
///
/// Without this, every ALU result lands in a scratch and is then copied to
/// the pin: `add_w(W0,X23,X24); mov_w(X23,W0)` where the stencil compiler
/// emits `adds_w(X23,X23,X25)` in place. The MOV is pure overhead and it
/// was the whole remaining size gap to Tier 0.
///
/// Four conditions, and the third is the one with teeth.
void JitCompiler::ir32_plan_inplace(Ir32EmitState& st, usize begin,
                                    usize end) {
    const ir::IrBlock& ir_block = m_ir_block;
    for (usize d = begin; d < end; ++d) {
        const ir::Inst& def = ir_block.insts[d];
        if (!def.defines_value() || def.type != ir::Type::I32) continue;
        if (def.op == ir::Op::GprRead) continue;  // already in its pin

        // 1. The value's home must be a pinned guest register, named by a
        //    `GprWrite` of exactly this value.
        usize w = end;
        for (usize j = d + 1; j < end; ++j) {
            const ir::Inst& use = ir_block.insts[j];
            if (use.op == ir::Op::GprWrite &&
                use.operands[1].kind == ir::OperandKind::Value &&
                use.operands[1].as_value() == def.result) {
                w = j;
                break;
            }
        }
        if (w == end) continue;
        const u8 guest = ir_block.insts[w].operands[0].reg_index;
        const u8 pin = pinned_gpr32(guest);
        if (pin == 0xFF) continue;

        // 2. Nothing may read the value after that write; the pin is the
        //    architectural home from then on and a later reader would be
        //    reading it by a name we no longer track.
        bool used_after = false;
        for (usize j = w + 1; j < end && !used_after; ++j) {
            const ir::Inst& later = ir_block.insts[j];
            for (u32 k = 0; k < later.operand_count; ++k) {
                if (later.operands[k].kind == ir::OperandKind::Value &&
                    later.operands[k].as_value() == def.result) {
                    used_after = true;
                    break;
                }
            }
        }
        if (used_after) continue;

        // 3. **Nothing between the definition and the write may read the
        //    OLD value of that pin.** Writing the result early destroys
        //    the guest register's previous contents, and a flag record can
        //    still need them: `neg eax` publishes `Neg32`, whose
        //    materialization reconstructs flags from the ORIGINAL EAX. Put
        //    the result in X23 at the NEG and the `defflags` that follows
        //    reads the result where the original belonged -- the exact
        //    wrong-flags bug this emitter already hit once, reintroduced
        //    by an optimization instead of by an ordering.
        bool reads_old_pin = false;
        for (usize j = d + 1; j <= w && !reads_old_pin; ++j) {
            const ir::Inst& mid = ir_block.insts[j];
            for (u32 k = 0; k < mid.operand_count; ++k) {
                if (mid.operands[k].kind != ir::OperandKind::Value) continue;
                const ir::ValueId v = mid.operands[k].as_value();
                if (v != def.result && st.home_pin[v] == guest) {
                    reads_old_pin = true;
                    break;
                }
            }
        }
        if (reads_old_pin) continue;

        // 4. Nothing between may fault. Committing the destination early
        //    would expose a half-executed guest instruction to the fault
        //    handler, which harvests exactly these pins. Vacuous for this
        //    op set, and precisely the assumption a later op set breaks.
        bool faults_between = false;
        for (usize j = d + 1; j <= w; ++j) {
            if (ir_block.insts[j].may_fault) { faults_between = true; break; }
        }
        if (faults_between) continue;

        st.inplace[def.result] = pin;
    }
}

/// Per guest instruction, before its first op is lowered: find its op range,
/// plan the survivor, pool and in-place homes over it, capture an incoming
/// CF merge, arm the cold-stub replay and publish the RIP on the region
/// path. Returns the end of the op range.
usize JitCompiler::ir32_begin_instruction(Ir32EmitState& st, usize op,
                                          u64 rip) {
    const ir::IrBlock& ir_block = m_ir_block;

    if (st.current_rip != rip) st.current_rip = rip;

    // This guest instruction's op range, then the in-place plan over it.
    // `home_pin` must be populated for the range before planning, since
    // condition 3 asks which values live in which pin.
    usize range_end = op;
    while (range_end < ir_block.insts.size() &&
           ir_block.insts[range_end].guest_rip == rip) {
        const ir::Inst& scan = ir_block.insts[range_end];
        // Only a FULL-WIDTH read aliases its pin. A narrow read is an
        // EXTRACT -- `al` is bits 7:0 of X23, not X23 -- so recording a pin
        // home for it makes `needs_slot` skip it, leaves it with no pool
        // register, and drops every narrow operand into the same fallback
        // scratch. Measured symptom: `cmp al,bl` computed BL-BL and
        // reported ZF, `test al,bl` computed BL&BL.
        if (scan.op == ir::Op::GprRead && scan.defines_value() &&
            scan.type == ir::Type::I32) {
            const u8 p = pinned_gpr32(scan.operands[0].reg_index);
            if (p != 0xFF) st.home_pin[scan.result] = scan.operands[0].reg_index;
        }
        ++range_end;
    }
    st.survivor = plan_survivor(ir_block, st.home_pin, op, range_end);
    // One reused mask rather than a fresh vector per guest instruction:
    // this runs inside block compilation, and the previous instruction's
    // survivor must not leak into this one's plan.
    if (st.prev_survivor != ir::kInvalidValue) st.survivor_mask[st.prev_survivor] = 0;
    if (st.survivor != ir::kInvalidValue) st.survivor_mask[st.survivor] = 1;
    st.prev_survivor = st.survivor;
    if (!st.block_pool)
        (void)plan_pool_registers(ir_block, op, range_end, st.home_pin,
                                  st.survivor_mask, &st.pool_reg);
    ir32_plan_inplace(st, op, range_end);

    // A CF MERGE in this instruction captures the incoming carry FIRST,
    // before any operand is materialized.
    //
    // `emit_lazy_cf_to_call_tmp` clobbers X0-X4 -- this emitter's entire
    // scratch pool -- and may make a helper call. Capturing it after the
    // operands were loaded would destroy them. The stencil path emits it
    // in exactly the same position for exactly this reason
    // (`ops/arithmetic.cpp:1606`: "emit_guest_load32 clobbers W3, so a
    // register +1 would increment by the region base instead of 1").
    //
    // It also honours a live CLC/STC/CMC overlay before any NZCV or
    // FlagOp fast path, which is what makes `ADD; CLC; INC` inherit the
    // forced carry rather than the ADD's.
    [[maybe_unused]] bool captured_cf = false;
    for (usize j = op; j < range_end; ++j) {
        if (ir_block.insts[j].op == ir::Op::DefFlags &&
            ir_block.insts[j].operand_count == 3) {
            const CarrySource saved = m_flags.incoming_carry_source;
            m_flags.incoming_carry_source =
                in_block_carry_source(ir_block, j);
            emit_lazy_cf_to_call_tmp();
            m_flags.incoming_carry_source = saved;
            captured_cf = true;
            break;
        }
    }

    // Arm the cold-stub record replay for this guest instruction. Cleared
    // and re-armed per instruction so a stub belonging to an uncovered
    // instruction cannot inherit a stale plan.
    // The vector pool is reused per guest instruction. `vloc` needs no
    // clearing: values are SSA and RIP-local, so no entry from a previous
    // instruction can be read.
    st.vnext = 0;
    st.xmm_reads.clear();

    m_ir_stub_replay = StubFlagReplay{};
    for (const Ir32EmitState::ResolvedPlan& r : st.resolved_plans) {
        if (rip >= r.first_rip && rip <= r.last_rip) {
            m_ir_stub_replay = r.replay;
            break;
        }
    }

    // Region-cache lowering raises through a helper that deliberately does
    // NOT set RIP (it assumes the caller already did), so an instruction
    // that can fault publishes its own address first. On the linear path
    // (the 32-bit production default) a bad access is a real signal and
    // the handler recovers the RIP from the side table below, so this is
    // dead work and is skipped.
    if (st.region_path) {
        for (usize j = op; j < range_end; ++j) {
            if (!ir_block.insts[j].may_fault) continue;
            emit_update_rip(rip);
            break;
        }
    }

    return range_end;
}

/// Lower one IR op: the thin per-opcode dispatcher.
void JitCompiler::ir32_emit_op(Ir32EmitState& st, usize op, usize range_end) {
    const ir::IrBlock& ir_block = m_ir_block;
    const ir::Inst& in = ir_block.insts[op];
    const auto forwarded_xmm = st.xmm_reads.visit(in);
    switch (in.op) {
    case ir::Op::FlagsIn:
        break;  // architectural state; consumers read CpuState
    case ir::Op::GprRead:
        ir32_emit_gpr_read(st, in);
        break;
    case ir::Op::Const:
        ir32_emit_const(st, in);
        break;
    case ir::Op::Add: case ir::Op::Sub: case ir::Op::And:
    case ir::Op::Or:  case ir::Op::Xor:
        ir32_emit_alu(st, in, op);
        break;
    case ir::Op::Not:
        ir32_emit_not(st, in);
        break;
    case ir::Op::Neg:
        ir32_emit_neg(st, in);
        break;
    case ir::Op::Lea:
        ir32_emit_lea(st, in, op, range_end);
        break;
    case ir::Op::Shl:
    case ir::Op::Shr:
    case ir::Op::Sar:
        ir32_emit_shift(st, in);
        break;
    case ir::Op::Zext:
    case ir::Op::Sext:
        ir32_emit_extend(st, in);
        break;
    case ir::Op::Load:
        ir32_emit_load(st, in, op, range_end);
        break;
    case ir::Op::Store:
        ir32_emit_store(st, in, op, range_end);
        break;
    case ir::Op::Jcc:
        ir32_emit_jcc(st, in);
        break;
    case ir::Op::CondExit:
        ir32_emit_cond_exit(st, in);
        break;
    case ir::Op::JmpIndirect:
        ir32_emit_jmp_indirect(st, in);
        break;
    case ir::Op::Jmp:
        ir32_emit_jmp(st, in);
        break;
    case ir::Op::GprWrite:
        ir32_emit_gpr_write(st, in);
        break;
    case ir::Op::SegBase:
        ir32_emit_seg_base(st, in);
        break;
    case ir::Op::XmmRead:
        ir32_emit_xmm_read(st, in, forwarded_xmm);
        break;
    case ir::Op::XmmWrite:
        ir32_emit_xmm_write(st, in);
        break;
    case ir::Op::VXor:
    case ir::Op::VAnd:
    case ir::Op::VOr:
        ir32_emit_vbitwise(st, in);
        break;
    case ir::Op::VInsertLow32:
        ir32_emit_vinsert_low32(st, in);
        break;
    case ir::Op::VZext32:
        ir32_emit_vzext32(st, in);
        break;
    case ir::Op::VLow32:
        ir32_emit_vlow32(st, in);
        break;
    case ir::Op::DefFlags:
        ir32_emit_def_flags(st, in, op);
        break;
    default:
        break;  // unreachable: ir_emit_feasible rejected it
    }
}

void JitCompiler::ir32_emit_gpr_read(Ir32EmitState& st, const ir::Inst& in) {
    if (in.type == ir::Type::I8 || in.type == ir::Type::I16) {
        // A sub-register read is an EXTRACT, never an alias of the
        // pin: aliasing would hand the consumer all 32 bits and
        // `test al, al` would test EAX.
        //
        // The frontend already resolved AH/CH/DH/BH into the
        // high-byte index space, so this asks one shared question
        // rather than re-deriving the REX rule.
        const u8 idx = in.operands[0].reg_index;
        const bool high = ir::is_high_byte(in.type, idx);
        const u8 guest = ir::architectural_gpr(in.type, idx);
        const u8 dst = ir32_alloc_for(st, in.result);
        const u8 pin_src = pinned_gpr32(guest);
        u8 src = dst;
        if (pin_src != 0xFF) {
            src = pin_src;
        } else {
            emit_load_gpr32(dst, guest);
        }
        emit(arm64::ubfx_w(
            dst, src, high ? 8 : 0,
            in.type == ir::Type::I8 ? 8 : 16));
        st.loc[in.result] = dst;
        return;
    }
    const u8 pin = pinned_gpr32(in.operands[0].reg_index);
    if (pin != 0xFF) {
        st.loc[in.result] = pin;  // already resident; emit nothing
    } else {
        const u8 dst = ir32_alloc_for(st, in.result);
        emit_load_gpr32(dst, in.operands[0].reg_index);
        st.loc[in.result] = dst;
    }
}

void JitCompiler::ir32_emit_const(Ir32EmitState& st, const ir::Inst& in) {
    const u8 dst = ir32_alloc_for(st, in.result);
    ir32_emit_const_op(dst, in);
    st.loc[in.result] = dst;
}

void JitCompiler::ir32_emit_alu(Ir32EmitState& st, const ir::Inst& in,
                                usize op) {
    const u8 a = ir32_reg_of(st, in.operands[0]);
    const u8 b = ir32_reg_of(st, in.operands[1]);
    const u8 dst = ir32_alloc_for(st, in.result);
    // The FLAG-SETTING form when this result's flags were marked
    // resident in PSTATE. Same result either way; the S-form just
    // additionally leaves NZCV meaning what the record says, which
    // is what lets the block's branch be one `B.cond`.
    const bool s_form = nzcv_resident_result(m_ir_block, op);
    switch (in.op) {
        case ir::Op::Add:
            emit(s_form ? arm64::adds_w(dst, a, b)
                        : arm64::add_w(dst, a, b));
            break;
        case ir::Op::Sub:
            emit(s_form ? arm64::subs_w(dst, a, b)
                        : arm64::sub_w(dst, a, b));
            break;
        case ir::Op::And:
            emit(s_form ? arm64::ands_w(dst, a, b)
                        : arm64::and_w(dst, a, b));
            break;
        case ir::Op::Or:  emit(arm64::orr_w(dst, a, b)); break;
        default:          emit(arm64::eor_w(dst, a, b)); break;
    }
    st.loc[in.result] = dst;
}

void JitCompiler::ir32_emit_not(Ir32EmitState& st, const ir::Inst& in) {
    const u8 dst = ir32_alloc_for(st, in.result);
    emit(arm64::mvn_w(dst, ir32_reg_of(st, in.operands[0])));
    st.loc[in.result] = dst;
}

void JitCompiler::ir32_emit_neg(Ir32EmitState& st, const ir::Inst& in) {
    // No `neg_w` encoder exists; SUB from WZR is what the stencil
    // lowering uses too (ops/arithmetic.cpp).
    const u8 dst = ir32_alloc_for(st, in.result);
    emit(arm64::sub_w(dst, 31, ir32_reg_of(st, in.operands[0])));
    st.loc[in.result] = dst;
}

/// Whether the sum @p in need not be formed: `[pin + disp]` whose uses are the
/// addresses of this instruction's direct accesses, which take the base and the
/// displacement themselves, and at the end a write to a pin, which forms it
/// there. That is a PUSH: ESP moves once its store has retired.
bool JitCompiler::ir32_defer_lea(Ir32EmitState& st, const ir::Inst& in, usize op,
                                 usize range_end) {
    if (!direct32_possible() || in.op != ir::Op::Lea ||
        in.operands[1].kind == ir::OperandKind::Value) {
        return false;
    }
    const i64 disp = static_cast<i64>(in.operands[3].payload);
    const ir::ValueId base = in.operands[0].as_value();
    if (disp < -256 || disp > 255 || st.home_pin[base] == 0xFF ||
        st.inplace[in.result] != 0xFF) {
        return false;
    }
    const ir::IrBlock& block = m_ir_block;
    bool written = false;     // a write to a pin has taken it
    bool base_gone = false;   // the base's register has been written
    for (usize j = op + 1; j < block.insts.size(); ++j) {
        const ir::Inst& use = block.insts[j];
        for (u32 k = 0; k < use.operand_count; ++k) {
            if (use.operands[k].kind != ir::OperandKind::Value ||
                use.operands[k].as_value() != in.result) {
                continue;
            }
            if (written) continue;  // it lives in that register now
            if (j >= range_end || base_gone) return false;
            const bool address = k == 0 && (use.op == ir::Op::Load || use.op == ir::Op::Store);
            written = use.op == ir::Op::GprWrite && k == 1 &&
                      use.operands[0].type == ir::Type::I32 &&
                      pinned_gpr32(use.operands[0].reg_index) != 0xFF;
            if (!address && !written) return false;
        }
        if (j < range_end && use.op == ir::Op::GprWrite &&
            ir::architectural_gpr(use.operands[0].type, use.operands[0].reg_index) ==
                st.home_pin[base]) {
            base_gone = true;
        }
    }
    st.deferred[in.result] = static_cast<u32>(op);
    return true;
}

/// A load or store of @p width bytes through a 32-bit guest's view. It leaves
/// every register of the value pool alone.
bool JitCompiler::ir32_emit_direct(Ir32EmitState& st, u8 value, const ir::Inst& in, usize op,
                                   int width, bool store) {
    if (!direct32_possible()) return false;
    const ir::ValueId address = in.operands[0].as_value();
    if (store) publish_pending_stub_store();
    m_field.straight = true;
    m_field.only_use = true;
    bool done = false;
    if (const u32 at = st.deferred[address]; at != ~0u) {
        const ir::Inst& sum = m_ir_block.insts[at];
        done = emit_direct32_at(value, st.loc[sum.operands[0].as_value()],
                                static_cast<i32>(static_cast<i64>(sum.operands[3].payload)),
                                width, store);
    } else {
        // Nothing may read the address later if its words are to go.
        for (usize j = 0; j < m_ir_block.insts.size() && m_field.only_use; ++j) {
            const ir::Inst& use = m_ir_block.insts[j];
            for (u32 k = 0; k < use.operand_count; ++k) {
                if ((j > op || (j == op && k != 0)) &&
                    use.operands[k].kind == ir::OperandKind::Value &&
                    use.operands[k].as_value() == address) {
                    m_field.only_use = false;
                }
            }
        }
        done = emit_direct32(value, st.loc[address], width, store);
    }
    m_field.straight = m_field.only_use = false;
    return done;
}

void JitCompiler::ir32_emit_lea(Ir32EmitState& st, const ir::Inst& in, usize op,
                                usize range_end) {
    if (ir32_defer_lea(st, in, op, range_end)) return;
    const u8 dst = ir32_alloc_for(st, in.result);
    ir32_emit_lea_op(st, dst, in);
    st.loc[in.result] = dst;
}

void JitCompiler::ir32_emit_shift(Ir32EmitState& st, const ir::Inst& in) {
    const u8 d = ir32_alloc_for(st, in.result);
    const u8 a = ir32_reg_of(st, in.operands[0]);
    const u8 n = static_cast<u8>(in.operands[1].payload);
    switch (in.op) {
    case ir::Op::Shl: emit(arm64::lsl_w_imm(d, a, n)); break;
    case ir::Op::Shr: emit(arm64::lsr_w_imm(d, a, n)); break;
    default:          emit(arm64::asr_w_imm(d, a, n)); break;
    }
    st.loc[in.result] = d;
}

void JitCompiler::ir32_emit_extend(Ir32EmitState& st, const ir::Inst& in) {
    const u8 d = ir32_alloc_for(st, in.result);
    const u8 src = ir32_reg_of(st, in.operands[0]);
    const bool byte = in.operands[0].type == ir::Type::I8;
    if (in.op == ir::Op::Sext) {
        emit(byte ? arm64::sxtb_w(d, src) : arm64::sxth_w(d, src));
    } else {
        emit(byte ? arm64::uxtb_w(d, src) : arm64::uxth_w(d, src));
    }
    st.loc[in.result] = d;
}

void JitCompiler::ir32_emit_load(Ir32EmitState& st, const ir::Inst& in,
                                 usize op, usize range_end) {
    const u8 dst = ir32_alloc_for(st, in.result);
    if (ir32_emit_direct(st, dst, in, op, ir32_access_bytes(in), /*store=*/false)) {
        st.loc[in.result] = dst;
        return;
    }
    const u8 addr = ir32_reg_of(st, in.operands[0]);
    if (in.mem.width == ir::Type::I8 ||
        in.mem.width == ir::Type::I16) {
        // Both primitives zero-extend into the destination W
        // register, which is what the narrow value model wants:
        // every narrow value here is held zero-extended, so a
        // 32-bit ALU on it produces the right low bits and the
        // lazy record's own cast does the rest.
        if (in.mem.width == ir::Type::I8) {
            emit_guest_load8(dst, addr);
        } else {
            emit_guest_load16(dst, addr);
        }
        st.loc[in.result] = dst;
        ir32_remat_after_access(st, op, range_end);
        return;
    }
    // A faulting LDR does not write its destination, so putting
    // the result straight into the guest's pin is safe even here:
    // if the access faults, the pin still holds the architectural
    // value the fault handler will harvest.
    emit_guest_load32(dst, addr);
    st.loc[in.result] = dst;
    ir32_remat_after_access(st, op, range_end);
}

void JitCompiler::ir32_emit_store(Ir32EmitState& st, const ir::Inst& in,
                                  usize op, usize range_end) {
    const u8 value = ir32_reg_of(st, in.operands[1]);
    if (ir32_emit_direct(st, value, in, op, ir32_access_bytes(in), /*store=*/true)) return;
    const u8 addr = ir32_reg_of(st, in.operands[0]);
    if (in.mem.width == ir::Type::I8 ||
        in.mem.width == ir::Type::I16) {
        if (in.mem.width == ir::Type::I8) {
            emit_guest_store8(value, addr);
        } else {
            emit_guest_store16(value, addr);
        }
        ir32_remat_after_access(st, op, range_end);
        return;
    }
    // NZCV is handled INSIDE the primitive: it consults
    // `should_hold_nzcv()` and either brackets the store with the
    // [SP,#8] spill/fill or defers the save into its cold stub.
    // Doing it here as well would nest the depth counter and pay
    // twice.
    emit_guest_store32(value, addr);
    ir32_remat_after_access(st, op, range_end);
}

int JitCompiler::ir32_fused_condition(const ir::Inst& jcc) const {
    const auto& insts = m_ir_block.insts;
    for (usize i = static_cast<usize>(&jcc - insts.data()); i-- > 0;) {
        const ir::Inst& d = insts[i];
        if (d.op == ir::Op::DefFlags && d.result == jcc.operands[0].as_value()) {
            if (d.flags.nzcv == ir::NzcvKind::None) return -1;
            return fused_arm_cond(static_cast<NzcvState>(d.flags.nzcv), jcc.branch.cond);
        }
        // The claim was proven up to the first branch on these flags. One
        // that is fused leaves them as they are for the next.
        if (d.op == ir::Op::CondExit ? ir32_fused_condition(d) < 0 : ir::clobbers_nzcv(d)) {
            return -1;
        }
    }
    return -1;
}

/// A record that the way on overwrites unread: only the ways out store it. A
/// side exit does so whenever it is taken (FlagDef::exit_deferred, and one the
/// block ends with), the block's end when it is not linked
/// (FlagDef::link_miss_only), and a linked hop stores nothing.
///
/// Up to the last of these exits there are only branches on the host's flags
/// and commits to guest registers, so the operands stay where they are unless
/// such a commit goes to one of them.
bool JitCompiler::ir32_leave_record_to_exits(Ir32EmitState& st,
                                             const ir::Inst& in, usize op) {
    const auto& insts = m_ir_block.insts;
    const bool at_end = in.flags.link_miss_only;
    if ((!at_end && !in.flags.exit_deferred) || in.flags.shift_count != 0 ||
        in.operand_count != 2) {
        return false;
    }
    usize last = insts.size() - 1;
    if (!at_end) {
        while (last > op && (insts[last].op != ir::Op::CondExit ||
                             insts[last].operands[0].as_value() != in.result)) {
            --last;
        }
    }
    if (last <= op) return false;
    u8 src = ir32_reg_of(st, in.operands[0]);
    u8 dst = ir32_reg_of(st, in.operands[1]);
    for (usize i = op + 1; i <= last; ++i) {
        const ir::Inst& next = insts[i];
        switch (next.op) {
        case ir::Op::CondExit:
        case ir::Op::Jcc:
            // The evaluator of an unfused branch reads the record.
            if (next.operands[0].as_value() != in.result || ir32_fused_condition(next) < 0) {
                return false;
            }
            break;
        case ir::Op::Jmp:
            // A jump into the next part of a trace has no exit to store it.
            if (next.branch.return_site != ir::kInvalidRip ||
                part_next(PartEntry::Jump, next.branch.target)) {
                return false;
            }
            break;
        case ir::Op::GprWrite: {
            const ir::ValueId value = next.operands[1].as_value();
            const u8 home = pinned_gpr32(ir::architectural_gpr(next.operands[0].type,
                                                               next.operands[0].reg_index));
            const bool there = next.operands[0].type == ir::Type::I32 &&
                               st.deferred[value] == ~0u && st.loc[value] == home;
            if (!there && (home == src || home == dst)) return false;
            break;
        }
        default:
            return false;
        }
    }
    st.exit_record = {.armed = true, .op = in.flags.record, .src = src, .dst = dst};
    st.exit_flags = in.result;
    if (!at_end) return true;
    const u32 move = relocate_x0_operand(src, dst);
    for (const u8 reg : {src, dst}) {
        // What an exit writes before its store.
        if (reg == 0 || reg == 3 || reg == 4 || reg == 16 || reg == 17 || reg > 28) {
            st.exit_record = {};
            st.exit_flags = ir::kInvalidValue;
            return false;
        }
    }
    if (move != 0) emit(move);
    st.link_miss = {.armed = true, .op = in.flags.record, .src = src, .dst = dst};
    return true;
}

/// A branch out of the middle of the block. Every guest register is in its pin
/// between two instructions, so the taken edge is a stub behind the body, and
/// the way on is one branch not taken.
void JitCompiler::ir32_emit_cond_exit(Ir32EmitState& st, const ir::Inst& in) {
    IrSideExit e;
    e.arm = ir32_fused_condition(in);
    if (e.arm < 0) emit_eval_lazy_condition(in.branch.cond);
    e.branch_pos = m_code_buf.size();
    e.target = in.branch.target;
    if (st.exit_record.armed && st.exit_flags == in.operands[0].as_value()) {
        e.has_record = true;
        e.op = st.exit_record.op;
        e.src = st.exit_record.src;
        e.dst = st.exit_record.dst;
    }
    e.part_start = m_block_start_addr;
    e.part = m_trace_part;
    emit(0);  // patched where the exit is emitted
    view_past_exit(e.branch_pos);
    st.side_exits.push_back(e);
}

void JitCompiler::ir32_exit_to(const Ir32EmitState& st, u64 target, LinkEdge edge) {
    m_link_miss_flags = st.link_miss;
    emit_update_rip(target);
    if (!emit_linked_tail_continue(target, edge)) {
        emit_link_miss_flags();
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
    m_link_miss_flags.armed = false;
}

void JitCompiler::ir32_emit_jcc(Ir32EmitState& st, const ir::Inst& in) {
    // FUSED when the residency pass proved this condition's
    // producer also leaves its result in host PSTATE, and the
    // backend can read this particular x86 condition out of that
    // kind. `fused_arm_cond` is where the disagreements live: ARM
    // and x86 differ on the carry sense, ANDS clears C and V, and
    // parity has no NZCV equivalent at all.
    //
    // Fusion is purely an ADDITIONAL fast path. The lazy record is
    // still published -- a fault, or the next block, still needs the
    // architectural home -- which is exactly what the two-homes
    // lattice (`InCpuStateRecord` + a kind) is for. The one exception
    // is a record nobody can see (ir32_leave_record_to_exits).
    const int fused = ir32_fused_condition(in);

    if (fused < 0) {
        // `emit_eval_lazy_condition` clobbers W0-W4 and NZCV,
        // which is free at a terminator: the block ends here and
        // no IR value is live past it.
        emit_eval_lazy_condition(in.branch.cond);
    }

    const usize skip_pos = m_code_buf.size();
    emit(0);  // patched below: B.cond !cc / CBZ W0

    // IN-BLOCK LOOP: a taken edge back to this block's own start
    // branches straight to the body instead of leaving through the
    // tail.
    //
    // Without this, a tight loop pays a linked hop per iteration,
    // and every backward hop is counted against `kMaxLinkedHops`
    // (4095). Measured on crc32: 16,003 of 16,128 dispatcher
    // returns were `const tail: hop cap`, against ZERO for Tier 0,
    // which has had this since `find_in_block_loop_pos`. The
    // budget exists for thread control and lease bounds, not as a
    // throughput cap -- the right fix is not to spend it on an
    // edge that never has to leave the block.
    //
    // Restricted to `target == block start`, deliberately, where
    // Tier 0 also accepts any recorded in-block RIP. Tier 0's
    // stencils are independent per guest instruction, so entering
    // mid-block is safe there. Tier 1 allocates across
    // instructions (`pool_reg`/`survivor`), so a mid-block entry
    // could read a pool register that this path never wrote. The
    // block-start case re-executes the whole body and needs no
    // such assumption.
    //
    // The cap exit falls into the ordinary taken-edge tail below,
    // which publishes the TARGET rip. Exiting at the Jcc's own rip
    // (as Tier 0 does) would re-execute the branch and so would
    // need its flags still architecturally present -- exactly what
    // the recovery pass is allowed to elide.
    const bool in_block_loop =
        !m_block_is_64bit &&
        in.branch.target == m_block_start_addr;
    if (in_block_loop) {
        static_assert(MAX_IN_BLOCK_LOOP_ITERS == 0xFFFFu);
        emit(arm64::add_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
        // Bit 16 set means the counter reached 65536: skip the
        // backward branch and take the tail.
        emit(arm64::tbnz(REG_LOOP_CTR, 16, 8));
        const i32 loop_off =
            static_cast<i32>(m_body_start_pos -
                             m_code_buf.size()) * 4;
        emit(arm64::b_imm(loop_off));
        // Undo the increment so the published iteration count
        // stays exact on the exit path.
        emit(arm64::sub_w_imm(REG_LOOP_CTR, REG_LOOP_CTR, 1));
    }

    // Taken edge.
    ir32_exit_to(st, in.branch.target, LinkEdge::TermJcc);

    const usize nt_pos = m_code_buf.size();
    const i32 skip_off = static_cast<i32>(nt_pos - skip_pos) * 4;
    m_code_buf[skip_pos] =
        fused >= 0
            ? arm64::b_cond(static_cast<u8>(fused) ^ 1u, skip_off)
            : arm64::cbz_w(0, skip_off);

    // Fall-through edge.
    ir32_exit_to(st, in.branch.fallthrough, LinkEdge::TermFall);
}

void JitCompiler::ir32_emit_jmp_indirect(Ir32EmitState& st,
                                         const ir::Inst& in) {
    // The target is DATA, so there is no static successor to link
    // to and no `emit_update_rip` to use -- that helper
    // materializes a compile-time immediate. The runtime value is
    // published as the guest RIP, which is also the precondition
    // `emit_linked_tail_reg` states.
    //
    // `cpu->rip` is a u64 and a 32-bit guest's EIP is a W value, so
    // the MOV is doing real work: it zero-extends. Storing the X
    // register without it would publish whatever garbage sat in
    // the upper half.
    const u8 target = ir32_reg_of(st, in.operands[0]);
    emit(arm64::mov_w(REG_SCRATCH0, target));
    if (shadow_rspidx_active()) {
        // As the stencils lower RET, CALL r/m and JMP r/m (ops/control.cpp):
        // the callee comes back right behind the inline cache's BLR, and RIP
        // is published where the tail leaves the chain.
        m_rip_reg_pos = static_cast<usize>(-1);
        const bool is_ret = in.branch.is_return;
        const bool op16 = st.insn->prefixes.operand_size;
        const u32 args = st.insn->opcode == Opcode::RET_NEAR_IMM16
            ? static_cast<u16>(st.insn->operands[0].imm) : 0u;
        m_ret_release = is_ret && !op16 ? 4u + args : 0u;
        if (in.branch.return_site != ir::kInvalidRip && shadow_call_ind_enabled()) {
            m_shadow_call_ret_rip = in.branch.return_site;
        }
        m_ic_emit_ir = true;
        const bool tail = emit_linked_tail_reg(
            REG_SCRATCH0, /*try_rsb_first=*/false,
            /*native_ret=*/is_ret && !op16, /*api_call_tail=*/!is_ret,
            /*ic_site=*/in.guest_rip);
        m_ic_emit_ir = false;
        m_shadow_call_ret_rip = 0;
        if (tail) return;
    }
    // Preserve the target before the predictor clobbers X2.
    if (in.branch.return_site != ir::kInvalidRip) {
        emit_rsb_push(in.branch.return_site);
    }
    emit(arm64::str_x_uoff(REG_SCRATCH0, REG_CPU_STATE,
                           rip_offset() >> 3));
    m_rip_reg_pos = static_cast<usize>(-1);

    // A RET pops the RETURN-ADDRESS PREDICTOR before falling back
    // to the L1 lookup; an indirect JMP has no prediction to make.
    // Lowering both as a plain dispatcher exit -- which is what
    // this did before -- measured **7.7x slower** than the stencil
    // compiler on a call/ret loop, because every return paid a
    // full round trip. That regression was invisible until the
    // 32-bit bench set grew a `call_ret` kernel.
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

void JitCompiler::ir32_emit_jmp(const Ir32EmitState& st, const ir::Inst& in) {
    const bool is_call = in.branch.return_site != ir::kInvalidRip;
    if (is_call ? shadow_rspidx_active() &&
                      emit_linked_call_continue(in.branch.target, in.branch.return_site)
                : emit_inlined_jump(in.branch.target)) {
        return;
    }
    // Prime the return-address predictor before linking to the
    // callee. Without this every matching RET misses its RSB slot,
    // which is half of the 7.7x call/ret regression above.
    //
    // Emitted BEFORE `emit_update_rip`, because `emit_rsb_push`
    // clobbers X2/X16/X17/W3/W4 and `emit_update_rip` leaves the
    // target in X0 for the tail that follows it.
    if (is_call && !shadow_rspidx_active()) emit_rsb_push(in.branch.return_site);
    ir32_exit_to(st, in.branch.target, is_call ? LinkEdge::CallRel : LinkEdge::JmpRel);
}

void JitCompiler::ir32_emit_gpr_write(Ir32EmitState& st, const ir::Inst& in) {
    const ir::Type wt = in.operands[0].type;
    if (wt == ir::Type::I8 || wt == ir::Type::I16) {
        // x86's merge rule: `mov al,5` leaves EAX[31:8] alone and
        // `mov ah,5` writes bits 15:8. A bitfield insert into the
        // pin is exactly that, and it is why a narrow write is not
        // a move -- writing the whole pin would silently clear the
        // upper bits of a register the guest still needs.
        // Through the primitive, not a bare BFI at the pin: the
        // primitive owns the invalidation a register write implies
        // (`m_esp_frame_live`), and emitting the insert here
        // skipped it -- a stale ESP-frame cache and a host SIGSEGV.
        emit_merge_gpr_narrow(
            ir32_reg_of(st, in.operands[1]),
            ir::architectural_gpr(wt, in.operands[0].reg_index),
            ir::subregister_lsb(wt, in.operands[0].reg_index),
            wt == ir::Type::I8 ? 8 : 16);
        return;
    }
    if (const u32 at = st.deferred[in.operands[1].as_value()]; at != ~0u) {
        // `add` or `sub` of a constant, straight into the register.
        const u8 home = pinned_gpr32(in.operands[0].reg_index);
        ir32_emit_lea_op(st, home, m_ir_block.insts[at]);
        st.loc[in.operands[1].as_value()] = home;
        st.deferred[in.operands[1].as_value()] = ~0u;
    }
    // Elides to nothing when the value already lives in that pin.
    emit_store_gpr32(ir32_reg_of(st, in.operands[1]),
                     in.operands[0].reg_index);
    const auto value = in.operands[1].as_value();
    const u8 pin = pinned_gpr32(in.operands[0].reg_index);
    if (pin != 0xFF && st.home_pin[value] == 0xFF) {
        // After the commit this value has an architectural home;
        // helpers and fault recovery already preserve that pin.
        st.home_pin[value] = in.operands[0].reg_index;
        st.loc[value] = pin;
    }
}

void JitCompiler::ir32_emit_seg_base(Ir32EmitState& st, const ir::Inst& in) {
    const u8 d = ir32_alloc_for(st, in.result);
    emit(arm64::ldr_w_uoff(
        d, REG_CPU_STATE,
        seg_base_offset(static_cast<SegReg>(
            in.operands[0].payload)) >> 2));
    st.loc[in.result] = d;
}

void JitCompiler::ir32_emit_xmm_read(Ir32EmitState& st, const ir::Inst& in,
                                     ir::ValueId forwarded_xmm) {
    if (forwarded_xmm != ir::kInvalidValue) {
        st.vloc[in.result] = st.vloc[forwarded_xmm];
        return;
    }
    const u8 v = st.vnext++;
    st.vloc[in.result] = v;
    emit(arm64::ldr_q_uoff(
        v, REG_CPU_STATE,
        xmm_u64_off(in.operands[0].reg_index, 0) >> 4));
}

void JitCompiler::ir32_emit_xmm_write(Ir32EmitState& st, const ir::Inst& in) {
    emit(arm64::str_q_uoff(
        st.vloc[in.operands[1].as_value()], REG_CPU_STATE,
        xmm_u64_off(in.operands[0].reg_index, 0) >> 4));
}

void JitCompiler::ir32_emit_vbitwise(Ir32EmitState& st, const ir::Inst& in) {
    const u8 d = st.vnext++;
    st.vloc[in.result] = d;
    const u8 a = st.vloc[in.operands[0].as_value()];
    const u8 b = st.vloc[in.operands[1].as_value()];
    emit(in.op == ir::Op::VXor ? arm64::eor_v16b(d, a, b)
       : in.op == ir::Op::VAnd ? arm64::and_v16b(d, a, b)
                               : arm64::orr_v16b(d, a, b));
}

void JitCompiler::ir32_emit_vinsert_low32(Ir32EmitState& st,
                                          const ir::Inst& in) {
    // MOVSS xmm,xmm: bits 127:32 come from operand 0, bits 31:0
    // from operand 1. Copy then insert, rather than insert in
    // place, because operand 0 is an SSA value that a later op in
    // the same instruction could still read.
    const u8 d = st.vnext++;
    st.vloc[in.result] = d;
    emit(arm64::mov_v16b(d, st.vloc[in.operands[0].as_value()]));
    emit(arm64::ins_v_gpr(d, 0, ir32_reg_of(st, in.operands[1]),
                          arm64::VS_S));
}

void JitCompiler::ir32_emit_vzext32(Ir32EmitState& st, const ir::Inst& in) {
    // MOVSS xmm,m32: FMOV Sd,Wn writes lane 0 and zeroes the rest
    // of the register, which is exactly the architectural rule.
    const u8 d = st.vnext++;
    st.vloc[in.result] = d;
    emit(arm64::fmov_s_from_w(d, ir32_reg_of(st, in.operands[0])));
}

void JitCompiler::ir32_emit_vlow32(Ir32EmitState& st, const ir::Inst& in) {
    const u8 d = ir32_alloc_for(st, in.result);
    st.loc[in.result] = d;
    emit(arm64::fmov_w_from_s(
        d, st.vloc[in.operands[0].as_value()]));
}

void JitCompiler::ir32_emit_def_flags(Ir32EmitState& st, const ir::Inst& in, usize op) {
    // A definition the flag-demand pass proved dead emits nothing.
    // This is the pass's entire payoff: `emit_set_lazy_flags`
    // publishes an op byte plus two 64-bit words, and on a run of
    // ALU instructions all but the last of those stores is written
    // and immediately overwritten.
    if (in.flags.repr == ir::FlagRepr::Dead) return;
    if (ir32_leave_record_to_exits(st, in, op)) return;
    // The IR's FlagDef is the authority on whether this record is
    // published, so Tier 0's liveness side table must not also get
    // a vote: `emit_set_lazy_flags` silently emits nothing when
    // `m_omit_lazy_current` is set, and that flag belongs to the
    // stencil path's analysis, not this one.
    m_omit_lazy_current = false;
    m_omit_lazy_keep_overlay = false;
    // Operand 0 -> flag_src (the x86 source operand), operand 1 ->
    // flag_dst (the result). This is the contract stated in
    // ir_frontend.cpp and it matches emit_set_lazy_flags' own
    // parameter meaning; asserting it here rather than re-deriving
    // it is deliberate, because getting it backwards is wrong only
    // for asymmetric operands.
    if (in.flags.shift_count != 0) {
        // `flag_dst` is `(count << 32) | result`, so this needs
        // THREE inputs where every other record needs two. The
        // count is a compile-time constant on the FlagDef and is
        // materialized here; `emit_set_shift_lazy_flags` is the
        // same primitive the stencil path uses, so the two tiers
        // cannot disagree about the packing.
        emit_mov_imm32(REG_SCRATCH4, in.flags.shift_count);
        emit_set_shift_lazy_flags(in.flags.record,
                                  ir32_reg_of(st, in.operands[0]),
                                  REG_SCRATCH4,
                                  ir32_reg_of(st, in.operands[1]));
        return;
    }
    if (in.operand_count == 3) {
        // The CF-preserving publisher packs
        // `flag_src = (CF << 32) | u32(original)`, reading the
        // original at X width -- so it must be zero-extended first.
        // A 32-bit block's pin carries bits 31:0 only and its
        // upper half is not guaranteed clean, so passing the pin
        // directly would OR guest garbage into the carry byte.
        //
        // REG_SCRATCH4 is the temp: outside this emitter's pool,
        // and not REG_SCRATCH3, which the publisher itself uses.
        // (`emit_lazy_cf_to_call_tmp` clobbered W4 earlier, but it
        // ran before any of this instruction's operands existed.)
        emit(arm64::mov_w(REG_SCRATCH4, ir32_reg_of(st, in.operands[0])));
        emit_set_lazy_flags_preserve_cf(
            in.flags.record, REG_SCRATCH4,
            ir32_reg_of(st, in.operands[1]), REG_CALL_TMP);
    } else {
        emit_set_lazy_flags(in.flags.record,
                            ir32_reg_of(st, in.operands[0]),
                            ir32_reg_of(st, in.operands[1]));
    }
}

/// Per-instruction bookkeeping the stencil loop performs inside
/// `compile_instruction`. Dropping any of it is invisible until
/// something needs it: a missing RIP interval is a wrong fault address,
/// a missing coverage record silently lowers the ISA ratchet.
void JitCompiler::ir32_commit_instruction(const DecodedInstruction& instr,
                                          u64 rip, u32 arm_before,
                                          bool recorded, u32 recorded_index) {
    if (recorded) {
        m_insn_arm_end[recorded_index] = static_cast<u32>(m_code_buf.size());
    }
    ++m_block_native_insns;
    // The IR tier only emits when it has a real lowering for the
    // instruction, so every instruction it commits is Native by
    // construction; it has no helper or delegate path of its own.
    coverage::record_compiled(instr.opcode, form_key(instr),
                              m_block_is_64bit, LowerKind::Native);
    if (stats::enabled()) {
        const u32 arm_words =
            static_cast<u32>(m_code_buf.size()) - arm_before;
        stats::record_insn(instr.opcode, m_block_is_64bit, true, arm_words);
        m_stats_insns.push_back(stats::InsnSite{
            rip, static_cast<u32>(instr.opcode),
            static_cast<u32>(instr.length), arm_before, arm_words});
    }
}

/// Translate the pass's guest-level recovery plans into per-instruction
/// descriptors the fault handler can act on.
///
/// The pass reasons about guest registers because it must -- it is deciding
/// an elision from dataflow, and knows nothing about pins. The pin map is
/// the backend's, and it is what turns "EAX" into "X23". Doing the
/// translation HERE, after emission, means it sees the same pin assignment
/// the block was actually compiled against.
///
/// A guest register with no pin cannot be recovered: the fault handler
/// reads the interrupted register file, and an unpinned register is only in
/// CpuState, whose value at the fault is whatever the block last flushed.
/// Such a plan is dropped, which simply means the record it would have
/// elided is... still elided. So this must not silently drop: it is a
/// correctness obligation the pass already discharged on the assumption
/// that this translation succeeds. Every guest index the planner allows is
/// pinned in a 32-bit block (0-7 map to X23-X26/X12/X13/X27/X28), so the
/// drop path is unreachable -- and it fails LOUD rather than quiet, because
/// a silent drop here is unpublished flags at a fault.
void JitCompiler::ir32_publish_flag_recovery() {
    const ir::IrBlock& ir_block = m_ir_block;
    for (const ir::FlagRecoveryPlan& plan : ir_block.flag_recovery) {
        if (!plan.active()) continue;
        JitFlagRecovery fr{};
        fr.flag_op = plan.flag_op;
        fr.width = 32;
        fr.mode = plan.recompute_dst ? JitFlagRecovery::RecomputeDst
                                     : JitFlagRecovery::DirectDst;
        bool ok = true;
        const auto place = [&](bool is_imm, u8 guest, u64 imm, u8& out_reg,
                               u64& out_imm) {
            if (is_imm) {
                out_reg = JitFlagRecovery::kImmediate;
                out_imm = imm;
                return;
            }
            const u8 pin = pinned_gpr32(guest);
            if (pin == 0xFF) { ok = false; return; }
            out_reg = pin;
        };
        place(plan.src_is_imm, plan.src_reg, plan.src_imm, fr.src_reg,
              fr.src_imm);
        place(plan.dst_is_imm, plan.dst_reg, plan.dst_imm, fr.dst_reg,
              fr.dst_imm);
        if (!ok) {
            std::fprintf(stderr,
                         "[ir] FATAL: flag-recovery plan names an unpinned "
                         "guest register; block 0x%llx\n",
                         static_cast<unsigned long long>(ir_block.entry_rip));
            std::abort();
        }
        for (u32 i = 0; i < m_insn_pos_count; ++i) {
            if (m_insn_rips[i] >= plan.first_rip &&
                m_insn_rips[i] <= plan.last_rip) {
                m_insn_flag_recovery[i] = fr;
            }
        }
    }
}

/// Terminate the block. The stencil path does this from inside the LAST
/// instruction's lowering (`is_last`), not after its loop, so skipping the
/// loop skips the terminator too -- and a block that falls off the end of
/// its own emitted code runs into whatever the arena holds next. That is a
/// SIGILL if you are lucky.
///
/// A block whose last op IS a branch already emitted both of its edges, so
/// emitting a fall-through tail after it would be dead code at best and, if
/// the branch's own tail were ever shorter than expected, a second entry
/// point into it.
void JitCompiler::ir32_emit_block_tail(u64 rip) {
    const ir::IrBlock& ir_block = m_ir_block;
    if (!ir_block.insts.empty() &&
        ir::is_terminator(ir_block.insts.back().op)) {
        return;
    }

    emit_update_rip(rip);
    if (!emit_linked_tail_continue(rip, LinkEdge::TermFall)) {
        emit(arm64::str_w_uoff(REG_LOOP_CTR, REG_CPU_STATE,
                               jit_iters_offset() >> 2));
        emit_epilogue(JitExecResult::Continue);
    }
}

}  // namespace vitreo::cpu::jit
