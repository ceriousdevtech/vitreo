// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_block_layout.hpp
/// @brief Per-block layout: shared exit stubs, deferred cold arms, per-instruction position tables, Tier 1 IR scratch.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_block_layout.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

    // Shared per-block "continue" exit stubs for linked-tail fallbacks.
    //
    // Every block tail (Jcc taken leg, Jcc fall-through leg, JMP, CALL, RET,
    // every cold Jcc stub) ended with a private 16-word copy of
    //     persist NZCV ; store 8 pins ; LDR X30,[SP],#16 ; MOV W0,#0 ; RET
    // A fused terminal Jcc alone carried two of them, ~32 of its 77 emitted
    // words. The body depends on nothing from the call site -- RIP and the
    // iteration counter are already in CpuState when control reaches it, and
    // NZCV comes either from live PSTATE or from the block's fixed [SP,#8]
    // spill slot -- so one copy per (persist mode) serves the whole block and
    // each site pays a single B.
    //
    // Index 0 = live-PSTATE persist, index 1 = [SP,#8]-spilled persist.
    static constexpr u32 kContinueExitVariants = 2;
    std::array<std::vector<usize>, kContinueExitVariants> m_continue_exit_pos;
    /// Where each variant's body was emitted; npos until a flush emits it.
    /// A split-placed block flushes once before its cold region, so the
    /// bodies its hot exits run sit in the hot part, and once after; sites
    /// the cold region adds branch back to a body already emitted.
    std::array<usize, kContinueExitVariants> m_continue_exit_body{};

    // L3: the block's shared in-chain API-call exit
    // (emit_shared_api_call_exit). Sites branch to its hot part (the slot
    // test), which branches to its cold part (the call) only for an
    // in-chain export. npos until a flush emits the hot part.
    std::vector<usize> m_api_exit_sites;
    usize m_api_exit_hot{static_cast<usize>(-1)};
    usize m_api_exit_to_cold{0};   // the hot part's B .call, patched later
    usize m_api_exit_plain{0};     // the hot part's .plain (continue exit)
    bool m_api_exit_cold_done{false};
    /// Emit the hot part (if any site needs it) and patch the sites. Runs
    /// before every continue-exit flush, in the hot part of a split block.
    void emit_flush_api_call_exit_stubs();
    /// Emit the cold part after the hot one, in the cold region of a split
    /// block (after m_hot_end_pos), and patch the hot part's B into it.
    void emit_flush_api_call_exit_cold();

    // Shared per-block linked-tail (L1 probe) stub. The probe body is fixed
    // apart from two things: the guest target, which emit_update_rip has
    // already left in REG_SCRATCH0 at every call site, and the (carry,
    // backward-edge) pair, which selects the NZCV-kind store and whether the
    // hop budget is charged. One stub per distinct pair therefore serves
    // every tail in the block, and a tail costs a single B instead of the
    // ~15-word probe plus the ~16-word epilogue behind it.
    // Set by emit_update_rip: the value it left in REG_SCRATCH0 and the
    // buffer index immediately after it. emit_linked_tail_continue reuses
    // that register only when both match exactly -- same value, and nothing
    // emitted since -- so a caller that does not update RIP first, or that
    // emits anything in between, provably cannot inherit a stale X0.
    u64   m_rip_reg_value{0};
    usize m_rip_reg_pos{static_cast<usize>(-1)};
    // Where that materialization began: a tail with a direct-link slot moves
    // it behind the slot, onto the fallthrough that is its only reader.
    usize m_rip_reg_start{static_cast<usize>(-1)};

    struct ContTailStub {
        bool backward{false};
        std::vector<usize> sites;
        /// Where the stub body was emitted; npos until the first flush that
        /// sees a site for it. Later sites branch back to it.
        usize emitted_pos{static_cast<usize>(-1)};
    };
    std::vector<ContTailStub> m_cont_tail_stubs;

    /// A lowering's rarely taken slow arm, emitted in the block's cold region
    /// rather than inline behind a `B` over it (defer_cold_arm()). Inline, the
    /// arm's words sit in the hot path's cache lines and the fast path pays a
    /// taken branch to skip them.
    struct ColdArmEntry {
        usize pos;                       ///< hot-path placeholder to the arm
        std::function<u32(i32)> encode;  ///< its branch, for a byte displacement
    };
    struct DeferredColdArm {
        std::vector<ColdArmEntry> entries;
        usize resume_pos{0};             ///< where the arm branches back to
        std::function<void()> body;      ///< emits the arm, minus its last B
        // Emitter state at the deferral site that arm bodies read, restored
        // while `body` runs so the arm is exactly the words it would have
        // been inline.
        bool pins_live{false};
        bool linear_base_pinned{false};
        bool current_original_vex{false};
        u32 nzcv_hold_depth{0};
        u32 owner{~0u};  ///< index into m_insn_* of the deferring instruction
        u16 xmm_cache_live{0};  ///< reloaded before the arm rejoins
        bool calls_helper{true};  ///< false: the arm clobbers no V register
        bool resumes{true};       ///< false: `body` ends in an exit, no B back
    };
    std::vector<DeferredColdArm> m_deferred_cold_arms;
    /// Where each deferred arm landed, so a stub its body queued (an align
    /// check) still finds the instruction that owns it.
    /// Code of a guest instruction outside its own words (the cold side of an
    /// access): published as a second precise-RIP interval for that
    /// instruction, since a fault inside it is that instruction's fault.
    struct LeanVariantRange {
        usize begin;
        usize end;
        u32 owner;
    };
    std::vector<LeanVariantRange> m_lean_variant_ranges;

    struct ColdArmRange {
        usize begin;
        usize end;
        u32 owner;
    };
    std::vector<ColdArmRange> m_cold_arm_ranges;
    bool m_flushing_cold_arms{false};
    /// emit_flush_cold_mem_stubs is running: its accesses are cold already.
    bool m_flushing_cold_mem_stubs{false};

    /// Index into m_insn_* of the instruction that emitted the word at `pos`:
    /// the one whose interval holds it, or whose deferred cold arm does.
    [[nodiscard]] bool owning_insn(usize pos, u32& insn) const noexcept;

    // Loop-back tracking for Jcc compilation
    u32 m_body_start_pos{0};         // Code buffer index after prologue
    u32 m_link_entry_pos{1};         // Index of JIT-to-JIT entry (after pins)
    // Index where the block's cold region starts: everything emitted after the
    // hot body and its per-block linked-tail stubs (memory slow paths, align /
    // raise / UD2 stubs, mid-block Jcc taken exits; the shared continue exits
    // too, unless the block is laid out for split placement, which keeps the
    // ones its hot exits use in the hot part). 0 until compile() reaches that
    // point.
    u32 m_hot_end_pos{0};
    u32 m_call_entry_pos{std::numeric_limits<u32>::max()};
                                        // Native guest-CALL landing pad
    GuestAddr m_block_start_addr{0}; // Guest address of current block
    GuestAddr m_diagnostic_instruction_rip{0}; // Inline recorder's exact site
    bool m_direct_given_up{false};  // direct_access_given_up(), once a compile
    // Its length in bytes (0 outside an instruction): with the RIP, the
    // instruction a volatile-metadata lookup asks about (access_relaxed).
    u8 m_diagnostic_instruction_len{0};
    // Guest RIP → ARM buffer index for each insn compiled in this block.
    // A backward Jcc whose target is one of these (not only block start)
    // can B to that offset instead of exiting to the dispatcher.
    static constexpr u32 kMaxInsnArmPos = 192;
    std::array<u64, kMaxInsnArmPos> m_insn_rips{};
    /// Per guest instruction: how to rebuild a flag record the Tier 1 pass
    /// elided, if a fault lands in that instruction. Inactive
    /// (`flag_op == 0`) for every instruction unless the flag-recovery pass
    /// produced a plan covering it.
    std::array<JitFlagRecovery, kMaxInsnArmPos> m_insn_flag_recovery{};
    /// Per recorded instruction: bytes the fault paths add back to the guest
    /// RSP (JitFlagRecovery::rsp_undo), merged into the published sites.
    std::array<i8, kMaxInsnArmPos> m_insn_rsp_undo{};
    /// Recorded-site index of the instruction being lowered, or ~0u when it
    /// has none (past kMaxInsnArmPos). An undo needs a site to live on.
    u32 m_current_site{~0u};

    /// Set by `ir_emit_block` while lowering a guest instruction whose flag
    /// record was elided across a fault. Any cold store stub emitted for that
    /// instruction copies it and republishes the record before the helper can
    /// raise. Cleared at every instruction boundary.
    StubFlagReplay m_ir_stub_replay{};
    std::array<u32, kMaxInsnArmPos> m_insn_arm_pos{};
    std::array<u32, kMaxInsnArmPos> m_insn_arm_end{};
    /// m_xmm_cache as each recorded instruction began (VITREO_JIT_XMM_DSE).
    std::array<u16, kMaxInsnArmPos> m_insn_xmm_in{};
    u32 m_insn_pos_count{0};
    /// The first of them in the part of a trace being emitted. A loop inside
    /// the part may go back to any; what earlier parts know does not hold.
    u32 m_part_first_insn{0};
    std::array<GuestAddr, kMaxInsnArmPos> m_block_insn_rips{};
    u32 m_block_insn_rip_count{0};

    /// Tier 1 (ADR-0001) scratch, reused across compiles.
    ///
    /// `IrBlock::clear()` keeps capacity, so the steady state is zero
    /// allocations per block -- which is the reason this is a member and not a
    /// local. `m_ir_rips` is the per-instruction guest address table the IR
    /// frontend requires: `DecodedInstruction` carries no address, so it is
    /// re-derived by accumulating `length` from `block.start_addr`, the same
    /// walk `flag_liveness.cpp:389-393` does.
    ///
    /// This deliberately does not reuse `m_block_insn_rips`: that table is
    /// capped at `kMaxInsnArmPos` and stops filling when the cap is hit, so a
    /// long block would hand the frontend a SHORT address array while still
    /// reporting the full instruction count -- an out-of-bounds read whose
    /// symptom would be a wrong `guest_rip` on a fault.
    ir::IrBlock m_ir_block{};
    std::vector<u64> m_ir_rips;
    /// ir_build_block's per-instruction CFG dispatch hints (build_block's
    /// `cfg_dispatch_sites`).
    std::vector<u8> m_ir_cfg_sites;
    ir::BuildResult m_ir_result{};

    /// One IR block's snapshot-path allocation plan.
    ///
    /// Seam A runs after the pin ABI is selected and before the first ARM word
    /// is emitted, so the plan `ir_emit_feasible` must build to answer "can
    /// this be lowered" is exactly the plan `ir_emit_block` then needs.
    /// Building it twice cost roughly 3 us per long-mode compile and let the
    /// two copies disagree about which values live where. The containers are
    /// members so a steady-state compile reuses their capacity instead of
    /// constructing ten of them per block.
    struct IrSnapshotPlan {
        /// Which `ir_emit_block` branch feasibility chose, so emission does
        /// not re-derive `requires_snapshot_backing` over the whole block.
        bool snapshot_path{false};
        /// True when every pool-resident value fits the scratch registers.
        bool pooled{false};
        std::vector<u8> pin_home;      ///< ARM pin register holding it, or 0xFF
        /// 0 none, 1 Const, 2 GprRead, 3 address (pin `remat_reg` + `remat_bits`)
        std::vector<u8> remat_kind;
        std::vector<u8> remat_reg;
        std::vector<u8> remat_wide;
        std::vector<u64> remat_bits;
        std::vector<u8> assignment;    ///< pool register, or 0xFF
        std::vector<u8> spill_slot;    ///< slot index, or 0xFF; empty if unused
        std::vector<u8> needs_backing;
        std::vector<u32> seg_in;       ///< per op: segment its operands live in
        std::vector<u32> seg_out;      ///< per op: segment its result lives in
        std::vector<u32> def_at;
        std::vector<u8> zeroes;        ///< `plan_pool_registers` survivor input
        /// The guest pin a value is computed straight into, because its only
        /// remaining use is the commit to that register (ir_plan_snapshot_block
        /// states the conditions), or 0xFF.
        std::vector<u8> commit_pin;
        /// For a `commit_pin` value that is RSP moved down by this many bytes
        /// and committed before its instruction's one access: the
        /// instruction's `rsp_undo`, which both fault paths add back. 0 when
        /// the commit waits for the access instead.
        std::vector<i8> commit_undo;
        /// The pin a value lives in after its full-width commit, and the op
        /// index of that commit (commit_home / commit_at). Valid only when
        /// the register is not written again before the value's last use, so
        /// every later use reads the pin instead of a pool register or slot.
        std::vector<u8> commit_home;
        std::vector<u32> commit_at;
        /// Parked in `kIrSurvivor` (X21) from its definition to its last
        /// register use, instead of a spill slot (ir_plan_snapshot_block).
        std::vector<u8> survivor;
        /// Per op: its guest instruction holds a live CF merge, whose capture
        /// runs at the instruction's start and lives in X21 until the merge.
        std::vector<u8> insn_has_merge;
        /// The V register of every vector value (ir_plan_vectors), or 0xFF.
        std::vector<u8> vreg;
        std::vector<u8> loc;           ///< emission: value -> current register
        std::vector<u32> mat_seg;      ///< emission: segment it was last materialized in
    };
    mutable IrSnapshotPlan m_ir_plan;

    // Compiler-local, unplaced ARM prefixes. No guest buffers or arena
    // pointers are retained. Each slot is allocated only on first use.
    struct IrArmTemplate;
    std::array<std::shared_ptr<IrArmTemplate>, 8> m_ir_templates;
    IrArmTemplate* m_ir_template_hit{nullptr};
    IrArmTemplate* m_ir_template_fill{nullptr};
    u64 m_ir_template_hits{0};
    bool ir_template_plan(const BasicBlock& block);

    /// Build `m_ir_plan` for `block`. False means no allocation exists, which
    /// is a decline, not a fallback.
    [[nodiscard]] bool ir_plan_snapshot_block(const ir::IrBlock& block) const noexcept;

    // `ir_plan_snapshot_block`'s steps (ir_emit_plan.cpp), in its order.
    /// Size and clear every per-value / per-op table of `plan`.
    void ir_plan_reset(const ir::IrBlock& block, IrSnapshotPlan& plan) const noexcept;
    /// At each GPR read or write, record the next write of that same GPR.
    void ir_plan_next_write(const ir::IrBlock& block,
                            std::vector<u32>& next_write) const noexcept;
    /// Each value's last use and defining op index.
    void ir_plan_uses(const ir::IrBlock& block, std::vector<u32>& last_use,
                      std::vector<u32>& def_index) const noexcept;
    /// The V register of every vector value; false when the block needs a
    /// placement this scheme does not have (ir_emit_vector_plan.cpp).
    [[nodiscard]] bool ir_plan_vectors(const ir::IrBlock& block, IrSnapshotPlan& plan,
                                       const std::vector<u32>& last_use) const noexcept;
    /// Pin homes and rematerialization kinds of Const / GprRead values.
    void ir_plan_pin_homes(const ir::IrBlock& block, IrSnapshotPlan& plan,
                           const std::vector<u32>& next_write,
                           const std::vector<u32>& last_use) const noexcept;
    void ir_plan_rebuilt_addresses(const ir::IrBlock& block, IrSnapshotPlan& plan,
                                   const std::vector<u32>& next_write,
                                   const std::vector<u32>& last_use,
                                   const std::vector<u32>& def_index) const noexcept;
    /// The pin a value lives in after its first full-width commit.
    void ir_plan_commit_homes(const ir::IrBlock& block, IrSnapshotPlan& plan,
                              const std::vector<u32>& next_write,
                              const std::vector<u32>& last_use,
                              const std::vector<u32>& def_index) const noexcept;
    /// Values computed straight into the pin they are committed to.
    void ir_plan_commit_pins(const ir::IrBlock& block, IrSnapshotPlan& plan,
                             const std::vector<u32>& last_use,
                             const std::vector<u32>& def_index) const noexcept;
    /// `push`'s RSP - k committed before the store: k, or 0.
    [[nodiscard]] i8 ir_plan_rsp_undo_for(const ir::IrBlock& block,
                                          const std::vector<u32>& def_index,
                                          usize rising_until, usize d) const noexcept;
    /// Every read of `pin`'s old contents is dead by op d.
    [[nodiscard]] bool ir_plan_pin_reads_dead(const ir::IrBlock& block,
                                              const IrSnapshotPlan& plan,
                                              const std::vector<u32>& last_use,
                                              const std::vector<u32>& def_index,
                                              usize d, u32 w, u8 pin, ir::ValueId self,
                                              ir::ValueId also) const noexcept;
    /// Definitions whose commit (last use or first commit) is in the same insn.
    void ir_plan_commit_pin_defs(const ir::IrBlock& block, IrSnapshotPlan& plan,
                                 const std::vector<u32>& last_use,
                                 const std::vector<u32>& def_index,
                                 usize rising_until) const noexcept;
    /// Zero-extended narrow sources computed into their Zext's pin.
    void ir_plan_commit_pin_zexts(const ir::IrBlock& block, IrSnapshotPlan& plan,
                                  const std::vector<u32>& last_use,
                                  const std::vector<u32>& def_index) const noexcept;
    /// CF-merge instructions and the segment of every op.
    void ir_plan_segments(const ir::IrBlock& block, IrSnapshotPlan& plan) const noexcept;
    /// Values parked in `kIrSurvivor` across segments.
    void ir_plan_survivors(const ir::IrBlock& block, IrSnapshotPlan& plan,
                           const std::vector<u32>& last_use) const noexcept;
    /// Mark values that need spill backing; true when any does.
    [[nodiscard]] bool ir_plan_backing(const ir::IrBlock& block,
                                       IrSnapshotPlan& plan) const noexcept;

    // `ir_emit_feasible`'s steps (ir_emit_feasible.cpp). Each returns false
    // for a decline and sets `m_ir_emit_decline` exactly where the whole
    // check did.
    /// The long-mode / snapshot-backed half; builds `m_ir_plan` on success.
    [[nodiscard]] bool ir_feasible_snapshot_block(const ir::IrBlock& block) const noexcept;
    /// The 32-bit scalar half: survivors, per-op checks, pool pressure.
    [[nodiscard]] bool ir_feasible_scalar_block(const ir::IrBlock& block) const noexcept;
    /// Pre-pass: values read out of a pinned guest register live in its pin.
    void ir_feasible_scalar_pre_pin(const ir::IrBlock& block,
                                    std::vector<u8>& pre_pin) const noexcept;
    /// One op of the scalar main pass, in the pass's order.
    [[nodiscard]] bool ir_feasible_scalar_inst(const ir::IrBlock& block, const ir::Inst& in,
                                               std::vector<u64>& owner,
                                               std::vector<u8>& pin_home,
                                               const std::vector<u8>& is_survivor,
                                               bool block_pool) const noexcept;
    /// Is this op one the scalar emitter lowers?
    [[nodiscard]] bool ir_feasible_scalar_op(const ir::IrBlock& block, const ir::Inst& in,
                                             const std::vector<u8>& is_survivor) const noexcept;
    /// RIP-locality and pin-tombstone checks on the op's value operands.
    [[nodiscard]] bool ir_feasible_scalar_operands(const ir::Inst& in,
                                                   const std::vector<u64>& owner,
                                                   const std::vector<u8>& pin_home,
                                                   bool block_pool) const noexcept;
    /// A write to a pinned guest register tombstones the values in that pin.
    void ir_feasible_scalar_tombstone(const ir::Inst& in,
                                      std::vector<u8>& pin_home) const noexcept;
    /// A scratch value live across a memory access must be rematerializable
    /// or the survivor.
    [[nodiscard]] bool ir_feasible_scalar_access(const ir::IrBlock& block, const ir::Inst& in,
                                                 const std::vector<u64>& owner,
                                                 const std::vector<u8>& pin_home,
                                                 const std::vector<u8>& is_survivor) const noexcept;
    /// Record the op's defining guest RIP (and pin home for a pinned read).
    [[nodiscard]] bool ir_feasible_scalar_record_owner(const ir::Inst& in,
                                                       std::vector<u64>& owner,
                                                       std::vector<u8>& pin_home) const noexcept;
    /// Pool pressure over the block or per guest instruction.
    [[nodiscard]] bool ir_feasible_scalar_pool(const ir::IrBlock& block, bool block_pool,
                                               const std::vector<u8>& pre_pin,
                                               const std::vector<u8>& is_survivor,
                                               u16 commit_pin_mask) const noexcept;

    /// Gate-checked Tier 1 attempt. Called once per block at Seam A, before
    /// any ARM word is emitted. Sets `m_ir_emit_active` when the block will be
    /// lowered by `ir_emit_block` instead of the stencil loop.
    void ir_attempt_block(const BasicBlock& block);
    /// The policy half of the gate: VITREO_JIT_IR (or its default) admits
    /// this block to Tier 1. Says nothing about whether the IR accepts it.
    [[nodiscard]] bool ir_gate_open(const BasicBlock& block) const;

    /// When every successor redefines the flags before reading them or
    /// touching memory, publish the live-out record on the dispatcher
    /// exit only. A patched hop into that successor skips the store.
    /// Also counts the verdict when IR stats are on.
    void ir_measure_cross_block_flags() noexcept;

    /// Lower `m_ir_block` into `m_code_buf`, replacing the stencil compiler's
    /// per-instruction loop for this block only (ADR-0002). Cannot fail.
    void ir_emit_block(const BasicBlock& block);

    /// The named steps of `ir_emit_block`'s 32-bit pinned-ABI half
    /// (ir_emit.cpp). `Ir32EmitState` carries the per-block allocation state
    /// those steps share; it is defined in ir_emit.cpp.
    struct Ir32EmitState;
    void ir32_prepare_state(Ir32EmitState& st);
    static u8 ir32_reg_of(const Ir32EmitState& st, const ir::Operand& operand);
    static u8 ir32_alloc_for(const Ir32EmitState& st, ir::ValueId v);
    void ir32_emit_const_op(u8 dst, const ir::Inst& in);
    void ir32_emit_lea_op(const Ir32EmitState& st, u8 dst, const ir::Inst& in);
    void ir32_remat_after_access(const Ir32EmitState& st, usize access, usize end);
    void ir32_plan_inplace(Ir32EmitState& st, usize begin, usize end);
    usize ir32_begin_instruction(Ir32EmitState& st, usize op, u64 rip);
    void ir32_emit_op(Ir32EmitState& st, usize op, usize range_end);
    void ir32_emit_gpr_read(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_const(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_alu(Ir32EmitState& st, const ir::Inst& in, usize op);
    void ir32_emit_not(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_neg(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_lea(Ir32EmitState& st, const ir::Inst& in, usize op, usize range_end);
    [[nodiscard]] bool ir32_defer_lea(Ir32EmitState& st, const ir::Inst& in, usize op,
                                      usize range_end);
    [[nodiscard]] bool ir32_emit_direct(Ir32EmitState& st, u8 value, const ir::Inst& in,
                                        usize op, int width, bool store);
    void ir32_emit_shift(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_extend(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_load(Ir32EmitState& st, const ir::Inst& in, usize op,
                        usize range_end);
    void ir32_emit_store(Ir32EmitState& st, const ir::Inst& in, usize op,
                         usize range_end);
    void ir32_emit_jcc(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_cond_exit(Ir32EmitState& st, const ir::Inst& in);
    /// The ARM condition @p jcc branches on in the PSTATE its flag definition
    /// left, or -1.
    [[nodiscard]] int ir32_fused_condition(const ir::Inst& jcc) const;
    void ir32_emit_jmp_indirect(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_jmp(const Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_gpr_write(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_seg_base(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_xmm_read(Ir32EmitState& st, const ir::Inst& in,
                            ir::ValueId forwarded_xmm);
    void ir32_emit_xmm_write(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_vbitwise(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_vinsert_low32(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_vzext32(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_vlow32(Ir32EmitState& st, const ir::Inst& in);
    void ir32_emit_def_flags(Ir32EmitState& st, const ir::Inst& in, usize op);
    [[nodiscard]] bool ir32_leave_record_to_exits(Ir32EmitState& st, const ir::Inst& in,
                                                  usize op);
    void ir32_commit_instruction(const DecodedInstruction& instr, u64 rip,
                                 u32 arm_before, bool recorded,
                                 u32 recorded_index);
    void ir32_publish_flag_recovery();
    void ir32_emit_block_tail(u64 rip);

    /// The long-mode / snapshot-backed half of `ir_emit_block`, taken when
    /// `m_ir_plan.snapshot_path` is set (ir_emit_snapshot.cpp). Cannot fail.
    /// Its steps (`ir_snap_*`) are declared in jit_compiler_lowering.hpp,
    /// after the types they name.
    void ir_emit_snapshot_block(const BasicBlock& block);

    /// True when Seam A accepted this block AND `ir_emit_feasible` agreed, so
    /// the stencil instruction loop is skipped. Reset per block.
    bool m_ir_emit_active{false};
    /// Set by `ir_emit_feasible` when it declines, so the coverage report can
    /// distinguish a missing lowering from register pressure.
    mutable ir::DeclineReason m_ir_emit_decline{
        ir::DeclineReason::BackendUnsupported};

    // True if the current block is being compiled in 64-bit (long) mode.
    // When set, compile_instruction routes every opcode through the
    // interpreter-delegate stencil (no native x32-only stencils), and
    // emits 64-bit-safe RIP arg materialization + post-delegate
    // divergence checks.  Set by compile() from BasicBlock::is_64bit.
    bool m_block_is_64bit{false};
    /// Backward direct-link slots of this block keep the hop budget behind
    /// the generation guard, the form shared_body::place_transfer matches.
    bool m_guard_first_slot{false};

