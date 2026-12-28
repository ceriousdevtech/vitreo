// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file ir_emit_snapshot_state.hpp
/// @brief State shared by the snapshot emitter's translation units:
///        ir_emit_snapshot.cpp (scalars, flags, control flow, the driver) and
///        ir_emit_snapshot_vector.cpp (XMM homes and vector lowerings).

#pragma once

#include "ir_emit_internal.hpp"

namespace vitreo::cpu::jit {

/// An exit-deferred flag record (FlagDef::exit_deferred): its operands are
/// still in `src` / `dst`, untouched between the definition and the exits that
/// publish it. A constant source is `imm` and sits in no register.
struct JitCompiler::IrSnapshotDeferredRecord {
    bool valid{false};
    FlagState::FlagOp op{FlagState::FlagOp::None};
    u8 src{0};
    u8 dst{0};
    bool wide{false};
    bool src_imm{false};
    u64 imm{0};
    ir::ValueId flags{ir::kInvalidValue};
    /// Publish on a link miss only. The patched hop's successor
    /// redefines the flags before it can read them.
    bool link_miss{false};
};

/// Everything `ir_emit_snapshot_block` carries from one IR op to the next:
/// the plan, the per-value location maps and the whole-block analyses made
/// before the first ARM word is emitted.
struct JitCompiler::IrSnapshotEmitState {
    // CondExit taken edges, emitted after the body so the trace's hot
    // fall-through stays sequential (as the stencil path's cold Jcc
    // exits do). `arm` < 0: a CBNZ on the evaluated W0.
    // `record`: an exit-deferred flag record (FlagDef::exit_deferred) the
    // stub publishes before it leaves -- the taken edge is the only path on
    // which the record is architecturally live. Its operands are still in
    // `src` / `dst`, untouched between the B.cond and the stub.
    // `xmm_dirty`: XMM registers current only in their homes at the branch
    // (see "XMM homes" below); the stub stores them before it leaves.
    struct ColdExit {
        usize branch_pos; u64 target; int arm;
        IrSnapshotDeferredRecord record{};
        u16 xmm_dirty{0};
        // The recipe (IrBlock::flag_recovery index + 1; 0: none) the stub
        // makes the record with. An index: a template's exits belong to every
        // block of its shape, and each has its own constants.
        u32 recipe{0};
    };
    // CondExit taken edges to a `Join` further on in this block, until it is
    // bound (ir_snap_bind_join), with the emission-order state they carry.
    struct JoinEdge {
        usize branch_pos; u64 target; int arm;   // `arm` as in ColdExit
        IrSnapshotDeferredRecord record;
        u16 xmm_live, xmm_dirty;
        u32 recipe;                              // as in ColdExit
    };
    // An edge with work left to do before the join: publish its record, store
    // the dirty homes the join does not keep. Emitted after the body.
    struct JoinStub {
        usize branch_pos; int arm;
        IrSnapshotDeferredRecord record;
        u16 xmm_store; usize join_pos;
        u32 recipe;                              // as in ColdExit
    };
    // ---- Written-register forwarding ---------------------------------
    //
    // A guest register with no host home (R12-R15) is committed to CpuState
    // by `STR`, and the next read of it used to load it straight back: a
    // store-to-load round trip on whatever dependency chain runs through
    // that register. The host register the committed value came from still
    // holds it, so until that host register is written again, or the
    // segment ends (after which pool registers are not trusted), a
    // full-width read of the guest register at the same width uses it.
    // Emission-order knowledge only: nothing is assumed at the block head or
    // at a join.
    struct WrittenReg {
        u8 host{0xFF};
        bool wide{false};
        u32 seg{0};
    };

    IrSnapshotEmitState(const ir::IrBlock& block_in, IrSnapshotPlan& plan_in)
        : ir_block(block_in),
          plan(plan_in),
          op_count(block_in.insts.size()),
          pooled(plan_in.pooled),
          loc(plan_in.loc),
          mat_seg(plan_in.mat_seg),
          bind_zero(block_in.next_value, 0),
          flags_only(block_in.next_value, 0),
          resident_kind(block_in.next_value, ir::NzcvKind::None),
          fused_select_cc(block_in.next_value, -1),
          select_only(block_in.next_value, 0),
          carry_only(block_in.next_value, 0),
          pstate_flags(block_in.next_value, 0),
          selftest_src(block_in.next_value, 0),
          selftest_and(block_in.next_value, 0) {}

    const ir::IrBlock& ir_block;
    const IrSnapshotPlan& plan;
    const usize op_count;
    const bool pooled;
    std::vector<u8>& loc;        ///< `m_ir_plan.loc`
    std::vector<u32>& mat_seg;   ///< `m_ir_plan.mat_seg`
    // ---- XMM homes -----------------------------------------------------
    //
    // `plan.vreg` gives every vector value its register (ir_plan_vectors):
    // XMMn's reads and, where possible, the value written back to it live in
    // V(16+n), n < 15, the register the stencil tier's XMM cache uses for it.
    // Two masks say what those homes hold, in emission order:
    //   xmm_live   V(16+n) is XMMn's architectural value;
    //   xmm_dirty  ... and CpuState's copy is older (a subset of xmm_live).
    // An XMM write only marks its register dirty. The store happens at the
    // first point that needs CpuState current -- before a lowering that may
    // call a helper, before the block leaves -- so a register the block
    // writes again first is never stored for the earlier value. Between the
    // two, a cold memory stub or alignment check stores the live homes at its
    // entry (`xmm_flush`), and a hardware fault restores the dirty ones from
    // the saved context (JitFlagRecovery::xmm_in_v): the contract the stencil
    // tier's dead-store elimination already uses (jit_compiler_vector_state).
    //
    // Only while `xmm_homes_persist`: linear64 accesses with hardware
    // protection, whose every helper call sits in such a stub. Otherwise a
    // write is stored at once and nothing is live after an access.
    bool xmm_homes_persist{false};
    u16 xmm_live{0};
    u16 xmm_dirty{0};
    // ---- A block that branches back to its own start ---------------------
    //
    // Its last branch goes to `loop.label`, behind code that ran once on the
    // way in, and not to the block's start: what the body keeps in host
    // registers stays there from one iteration to the next. `xmm` are the homes
    // that hold their register at the label, loaded on the way in; `written`
    // are the ones of them the body writes, dirty at the label because on every
    // iteration but the first they are. Any other edge back to the start comes
    // in like a new entry.
    struct SelfLoop {
        bool active{false};
        usize label{0};
        u16 xmm{0};
        u16 written{0};
    };
    SelfLoop loop{};
    std::vector<ColdExit> cold_exits;
    std::vector<JoinEdge> join_edges;
    std::vector<JoinStub> join_stubs;
    // Record fixups at the point where the emitter knows their meaning.
    // Never infer a relocation by finding a matching bit pattern.
    struct Patch {
        usize index;
        usize pos;
        u8 dst;
        u8 src;
        u32 size;
        bool add;
    };
    bool recording{false};
    std::vector<Patch> patches;
    // The exit-deferred record of the definition just emitted, until the
    // exit that reads it (or anything the deferral did not plan for) is
    // reached. Publishing it is always correct; deferring is the saving.
    IrSnapshotDeferredRecord pending_record{};
    // The current definition's recipe (index + 1) while CpuState does not have
    // its record: a branch's taken edge makes it, and so does anything here
    // that turns out to read it.
    u32 owed_recipe{0};
    std::array<WrittenReg, 16> written{};
    // ---- Zero constants need no register ---------------------------
    //
    // ARM64 reads register 31 as WZR/XZR in every data-processing operand
    // position, so a zero constant can be bound there instead of being
    // materialized -- removing both the MOV and the pool slot. NOT in an
    // ADDRESS position: register 31 is SP there, not zero, so a zero
    // constant that reaches a Load/Store address or a Lea base is
    // materialized normally.
    std::vector<u8> bind_zero;
    // ---- Results consumed only by a flag definition ------------------
    //
    // `cmp` and `test` discard their result; only the lazy record wants
    // it. That alone does not let the ARM result register go away -- the
    // record stores the value, and recovers the first operand from it --
    // but it does when the SECOND operand is zero, because the result is
    // then the first operand unchanged. That is the one-instruction
    // compare shape, and the same special case the stencil compiler has.
    std::vector<u8> flags_only;
    // ---- Results whose flags the terminal Jcc may read from PSTATE ----
    //
    // `assign_nzcv_residency` annotates the flag definition the block's
    // terminal Jcc reads when nothing after it can destroy host NZCV.
    // The producing ADD/SUB/AND then emits its S-form and claims the kind;
    // the claim survives only ops that provably leave PSTATE alone (see
    // `nzcv_before` below), so a store or helper between the producer and
    // the branch drops it and the branch falls back to the lazy record.
    // CF-merging (three-operand) definitions are excluded: their carry
    // capture is a helper that clobbers NZCV.
    std::vector<ir::NzcvKind> resident_kind;
    // EvalCc results taken off a live claim (the ARM condition, or -1),
    // and EvalCc results read only by a Select of their own guest
    // instruction -- those need no CSET when the Select fuses too.
    std::vector<i8> fused_select_cc;
    std::vector<u8> select_only;
    // EvalCc results whose one reader is the very next op, an ADC/SBB taking
    // its carry: a fused CS/CC condition is already host C (inverted for CC),
    // so the carry op reads C and no CSET is emitted. `pstate_flags` marks
    // keep_carry_in_pstate's definitions, which have no record to fall back
    // to.
    std::vector<u8> carry_only;
    std::vector<u8> pstate_flags;
    // ---- `test r, r` of the value the previous ALU op just computed ----
    //
    // Intel SDM Vol. 2B TEST: SF and ZF of r AND r are r's sign bit and zero
    // test, which the producing ADD/SUB/AND's S-form already leaves in N and
    // Z. C and V are the producer's, not TEST's cleared ones, so the claim is
    // NzOnly: JZ/JNZ/JS/JNS fuse, every other reader takes TEST's lazy
    // record, which is still published unchanged. Only a flag-neutral,
    // emission-free gap (register reads and writes, constants, killed flag
    // definitions) may separate the two.
    std::vector<u8> selftest_src;
    std::vector<u8> selftest_and;

    void forget_host(u8 host) {
        for (WrittenReg& w : written) {
            if (w.host == host) w.host = 0xFF;
        }
    }
    [[nodiscard]] u8 forwarded(u8 guest, bool wide_read, usize at) const {
        if (!ir_block.is_64bit || guest >= 16) return 0xFF;
        const WrittenReg& w = written[guest];
        if (w.host == 0xFF || w.wide != wide_read || w.seg != plan.seg_in[at]) {
            return 0xFF;
        }
        return w.host;
    }
    // `Sub8` is a 32-bit SUBS of ZERO-EXTENDED bytes: Z and C then match
    // x86 ZF/CF (nzcv_kind_for). Claimed only when both operands are
    // zero-extended by construction -- a byte load (LDRB), a byte
    // register extract (UBFX) or a constant that fits a byte.
    [[nodiscard]] bool zero_extended_byte(const ir::Operand& o) const {
        if (o.kind != ir::OperandKind::Value) return false;
        const ir::Inst& d = ir_block.insts[plan.def_at[o.as_value()]];
        if (d.result != o.as_value()) return false;
        if (d.op == ir::Op::Load) return d.mem.width == ir::Type::I8;
        if (d.op == ir::Op::GprRead) return d.type == ir::Type::I8;
        if (d.op == ir::Op::Const) return d.operands[0].payload <= 0xFFu;
        return false;
    }
    [[nodiscard]] ir::NzcvKind claim_kind(const ir::Inst& producer) const {
        const ir::NzcvKind kind = resident_kind[producer.result];
        if (kind == ir::NzcvKind::Sub8) {
            return producer.type == ir::Type::I8 &&
                           zero_extended_byte(producer.operands[0]) &&
                           zero_extended_byte(producer.operands[1])
                       ? kind : ir::NzcvKind::None;
        }
        // A narrow AND claims And through the width-shifted ANDS below.
        if (kind == ir::NzcvKind::And && producer.op == ir::Op::And &&
            (producer.type == ir::Type::I8 || producer.type == ir::Type::I16))
            return kind;
        if (producer.type != ir::Type::I32 && producer.type != ir::Type::I64)
            return ir::NzcvKind::None;
        return kind;
    }

    void plan_zero_bindings();
    void plan_nzcv_residency();
    void plan_select_fusion();
    void plan_carry_only_conditions();
    void plan_self_tests();
};

/// One IR op in flight: what the operand and result placement decided, for
/// the lowering and the bookkeeping after it.
struct JitCompiler::IrSnapshotOp {
    IrSnapshotOp(const ir::Inst& in_in, const std::vector<u8>& loc_in,
                 bool wide_in, usize at_in, u64 rip_in, u32 recorded_in)
        : in(in_in), loc(loc_in), wide(wide_in), at(at_in), next(at_in + 1),
          rip(rip_in), recorded(recorded_in) {}

    const ir::Inst& in;
    const std::vector<u8>& loc;        ///< the state's value -> register map
    const bool wide;                   ///< the result is I64
    const usize at;                    ///< this op's index
    const usize next;                  ///< the index after it
    const u64 rip;                     ///< its guest instruction
    const u32 recorded;                ///< that instruction's recorded site
    /// ADD/SUB immediate form: the constant second operand is encoded in the
    /// op (`imm1_bits`, negated when `imm1_negated`) and never materialized.
    bool imm1{false};
    bool imm1_negated{false};
    u32 imm1_bits{0};
    /// AND/ORR/EOR (immediate): `imm1` is also set, and the constant is a
    /// bitmask immediate.
    bool imm1_logical{false};
    u64 imm1_logical_bits{0};
    /// A flag record's constant source, written without a register of its
    /// own (ir_snap_record_source_imm).
    bool src_imm{false};
    u64 src_imm_bits{0};
    /// A killed or PSTATE-only flag definition: its operands are never read.
    bool emits_nothing{false};
    u8 dst{0};
    /// The NZCV claim live before this op's lowering.
    NzcvState nzcv_before{NzcvState::None};
    // Set by a lowering that emits a flag-setting instruction
    // without making it a claim (the `cmp reg, 0` form of Sub).
    bool flags_written{false};

    [[nodiscard]] u8 source(u32 k) const {
        return loc[in.operands[k].as_value()];
    }
};

}  // namespace vitreo::cpu::jit
