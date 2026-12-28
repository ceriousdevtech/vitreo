// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_lowering.hpp
/// @brief Instruction lowering: compile_instruction, flag-record omission and retry state, per-category opcode compilers.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_lowering.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

    /// Compile one decoded instruction. Returns false if unsupported.
    /// Thin wrapper over compile_instruction_impl that maintains the
    /// native-vs-delegate coverage counters (see jit_coverage.hpp).
    bool compile_instruction(const DecodedInstruction& instr,
                             u64 instr_rip, u64 next_rip,
                             bool is_last);

    /// Actual lowering selection. Sets m_last_insn_delegated when the
    /// instruction fell through to the interpreter delegate.
    bool compile_instruction_impl(const DecodedInstruction& instr,
                                  u64 instr_rip, u64 next_rip,
                                  bool is_last);

    /// compile_instruction_impl's steps (instruction_compilation.cpp), in
    /// the order it runs them. Each keeps its statements' original order.
    /// Hand the previous instruction's NZCV / carry / stub-store state on.
    void begin_instruction_flag_handoff();
    /// Register INC/DEC whose flags are dead: value update only.
    bool compile_flag_dead_register_incdec(const DecodedInstruction& instr);
    /// 32-bit native stencils; true when one claimed the instruction.
    bool compile_native32(const DecodedInstruction& instr,
                          u64 instr_rip, u64 next_rip,
                          bool is_last, bool disable_fpu_ops);
    /// Flag bookkeeping after compile_mov / compile_arithmetic / compile_sse
    /// claimed a 32-bit instruction.
    void note_native32_mov_flags(const DecodedInstruction& instr);
    void note_native32_arithmetic_carry_source(const DecodedInstruction& instr);
    void note_native32_sse_flags(const DecodedInstruction& instr);
    /// 64-bit native lowerings; true when one claimed the instruction.
    bool compile_native64(const DecodedInstruction& instr,
                          u64 instr_rip, u64 next_rip,
                          bool is_last, bool disable_fpu_ops);
    /// The one-instruction interpreter delegate (sets m_last_insn_delegated).
    bool compile_interpreter_delegate(const DecodedInstruction& instr,
                                      u64 instr_rip, u64 next_rip,
                                      bool is_last);
    /// Exit the block when the delegate left cpu->rip != next_rip.
    void emit_delegate_rip_divergence_exit(u64 next_rip);

    /// Set by compile_instruction_impl's delegate path, read by the wrapper.
    /// Block-local bookkeeping only; carries no correctness meaning.
    bool m_last_insn_delegated{false};

    /// When true, the next emit_set_lazy_flags(_64) is a no-op because
    /// within-block liveness proved this full-flag writer's result is dead
    /// (overwritten by a later full-flag writer before any consumer).
    bool m_omit_lazy_current{false};
    /// A live-out flag record proved dead at every direct successor. Armed
    /// only while the terminator is being emitted. The patched hop skips
    /// the store; every path back to the dispatcher emits it first.
    struct LinkMissFlags {
        bool armed{false};
        FlagState::FlagOp op{FlagState::FlagOp::None};
        u8 src{0};
        u8 dst{0};
        bool wide{false};
        bool src_imm{false};  ///< the source is `imm`; `src` names no register
        u64 imm{0};
    };
    LinkMissFlags m_link_miss_flags{};
    void emit_link_miss_flags();
    /// Set with m_omit_lazy_current when the omission was granted by the
    /// adjacent-ADC/SBB rule (flag_liveness marks it 2). The record itself is
    /// dead, but the CF/OF overlay clear that is normally part of publishing
    /// it is NOT: the consumer reads CF from PSTATE and the overlay would win
    /// over it, so a stale CLC/STC must still be retired here.
    bool m_omit_lazy_keep_overlay{false};
    /// Set on a forward Jcc whose taken edge the liveness internal-join proof
    /// discharged. Only then may the Jcc be compiled as a real intra-block
    /// branch, which has no cold stub to replay the predecessor's deferred
    /// lazy-flag store on.
    bool m_internal_join_jcc_current{false};
    std::vector<u8> m_omit_lazy;
    FlagLivenessScratch m_flag_liveness_scratch;
    std::vector<StencilFlagRecovery> m_stencil_flag_recovery;
    /// Per instruction: the owning publisher + 1 where an omitted publisher's
    /// record is absent from CpuState (compute_omit_lazy_flags). Emission
    /// there may read flags only from host NZCV; a record read, or a block
    /// truncated there so the interpreter would read it, sets
    /// m_elided_record_read, and the attempt is retried without crossing
    /// SETcc / CMOVcc (m_force_no_omit), which is the analysis that never
    /// relied on a reader fusing.
    std::vector<u32> m_elided_span;
    bool m_elided_live_current{false};
    bool m_elided_record_read{false};
    bool m_force_no_omit{false};
    bool m_retry_no_omit{false};
    /// The no-crossing attempt still read an elided record: the last attempt
    /// elides none (m_force_no_elide), so no read can be stale.
    bool m_force_no_elide{false};
    bool m_retry_no_elide{false};
    /// One compile() attempt; compile() wraps it with the no-omission retry.
    CompiledBlock* compile_attempt(const BasicBlock& block, std::optional<u64> source_hash = {});
    // compile_attempt()'s phases, in call order (jit_compiler.cpp). The
    // three structs are defined there: what flows between the phases, the
    // translation-store probe, and the block's backward-edge join targets.
    struct CompileAttempt;
    struct CompileStoreProbe;
    struct CompileFlagJoins;
    /// Engaged: the attempt ends with this result (nullptr included).
    using CompileStep = std::optional<CompiledBlock*>;
    void compile_hash_block(CompileAttempt& a);
    CompileStep compile_churn_gate(CompileAttempt& a);
    CompileStep compile_skip_gate(const BasicBlock& block);
    void compile_build_memo_key(CompileAttempt& a);
    CompiledBlock* compile_adopt_memo(CompileAttempt& a,
                                      bool compiler_lock_held = false);
    CompileStep compile_coalesce_claim(
        CompileAttempt& a, std::optional<JitCompileMemo::CompilationClaim>& claim);
    CompileStep compile_probe_translation_store(CompileAttempt& a,
                                                 CompileStoreProbe& ts,
                                                 bool allow_persistent_store);
    void compile_reset_emit_state(CompileAttempt& a);
    void compile_scan_flag_joins(const BasicBlock& block, CompileFlagJoins& joins);
    void compile_adopt_pin_layout(const SelectedPinLayout& selected_pins);
    CompileStep compile_tier1_seam(CompileAttempt& a);
    void emit_block_entry_prologue();
    /// The block's own dispatcher-entry frame: LR push and pin load (and the
    /// native-CALL landing pad). Omitted when execute() frames the block.
    void emit_block_entry_frame(bool shared_entry);
    /// Whether this block can be entered by a native guest CALL (and so
    /// carries a landing pad) and returns natively from its RETs: x64 code
    /// that native CALL slots link to -- translation-image code, whose CALL
    /// rel slots build_image_payload links, or arena code when
    /// VITREO_JIT_LINK_EDGES enables CallRel. Every x64 epilogue discards
    /// native frames regardless: a chain can hop from such code into any
    /// other with frames live.
    [[nodiscard]] bool native_callret_block() const noexcept;
    /// 32-bit code returns through the stack-indexed table
    /// (VITREO_JIT_SHADOW_RSPIDX): a 32-bit program on the linear window.
    [[nodiscard]] bool callret_table32() const noexcept;
    /// Bytes the 32-bit RET being lowered moved ESP by; 0 where its return
    /// address is not the 4 bytes the table goes by (66H RET).
    u32 m_ret_release{0};
    /// The landing pad of a block the dispatcher frames (it starts at its
    /// linked entry, so the pad cannot precede it): a cold arm that pushes
    /// the continuation frame and branches to the linked entry.
    void defer_native_call_landing_pad();
    void compile_pure_stack_proof(const BasicBlock& block, i32& stack_min,
                                  i32& stack_max);
    void compile_span_stack_proof(const BasicBlock& block, i32& stack_min,
                                  i32& stack_max);
    void compile_stack_proofs(const BasicBlock& block, i32& stack_min,
                              i32& stack_max);
    void emit_stack_entry_proof_check(i32 stack_min, i32 stack_max);
    void emit_block_entry_probes(const BasicBlock& block);
    void emit_block_bulk_prefix(const BasicBlock& block);
    /// Drop everything learned on one path into a point other paths reach.
    void forget_state_at_join();
    void compile_bind_instruction_joins(u64 rip, const CompileFlagJoins& joins,
                                        bool& forward_join,
                                        bool& homogeneous_forward_join);
    void compile_prepare_instruction_state(const BasicBlock& block, u32 i,
                                           u64 rip, bool is_last);
    /// @p segment: emit this VITREO_JIT_CALL_CONT_INLINE continuation
    /// segment instead of the block's own instructions (no entry counter,
    /// fault-site tables continue where the previous segment ended).
    CompileStep compile_emit_body(CompileAttempt& a,
                                  const CompileFlagJoins& joins,
                                  const BasicBlock* segment = nullptr);
    /// compile_emit_body for a trace mixed_plan_block cut into segments.
    CompileStep compile_emit_mixed_body(CompileAttempt& a, const BasicBlock& block);
    void compile_flush_block_tails(const BasicBlock& block);
    CompileStep compile_elided_read_retry(const BasicBlock& block);
    CompiledBlock* compile_finish_block(CompileAttempt& a,
                                        const CompileStoreProbe& ts);
    /// Where the first guarded read of an attempt happened, for its report:
    /// the instruction index, the publisher owning the elided span, and
    /// whether it was a record read (0) or a block truncated there (1).
    u32 m_elided_read_insn{0};
    u32 m_elided_read_owner{0};
    u8 m_elided_read_kind{0};
    u32 m_current_insn_index{0};
    /// The previous instruction's deferred record (m_incoming_stub_store) was
    /// just published inline on the hot path, so from here on that
    /// publisher's record IS in CpuState: its span no longer guards reads.
    void note_elided_record_republished() noexcept {
        if (m_current_insn_index == 0) return;
        note_elided_record_published(m_current_insn_index - 1);
    }
    /// Publisher @p publisher's skipped record was published inline after
    /// all (by the Jcc after it, or by its own store, see
    /// publish_pending_stub_store): from here on it IS in CpuState, so its
    /// span no longer guards reads.
    void note_elided_record_published(u32 publisher) noexcept {
        const u32 cur = m_current_insn_index;
        if (cur >= m_elided_span.size()) return;
        const u32 owner = publisher + 1;  // spans store the publisher + 1
        for (u32 k = owner; k < m_elided_span.size(); ++k) {
            if (m_elided_span[k] == owner) m_elided_span[k] = 0;
        }
        m_elided_live_current = m_elided_span[cur] != 0;
    }
    /// A lazy-record read is about to be emitted (kind 0), or the block is
    /// being truncated so the interpreter would read it (kind 1).
    void note_lazy_record_read(u8 kind = 0) noexcept {
        if (!m_elided_live_current || m_elided_record_read) return;
        m_elided_record_read = true;
        m_elided_read_insn = m_current_insn_index;
        m_elided_read_owner = m_current_insn_index < m_elided_span.size()
                                  ? m_elided_span[m_current_insn_index] : 0;
        m_elided_read_kind = kind;
    }

    /// Opcode of the next instruction in the block being compiled
    /// (Opcode::INVALID for the last one). Advisory lookahead only -- a
    /// lowering may use it to decide whether publishing NZCV is worth the
    /// spill tax it puts on the following instruction; never a correctness
    /// input.
    Opcode m_next_opcode{Opcode::INVALID};
    // Exact decoded lookahead used only for the adjacent ADD→self-TEST fold.
    // 0xFF unless the next instruction is TEST r32,r32 on one register.
    u8 m_next_self_test_gpr{0xFF};

    /// Count of natively-lowered instructions emitted into the block currently
    /// being compiled. Stashed into CompiledBlock so block execution can
    /// attribute native instruction counts at runtime.
    u32 m_block_native_insns{0};
    u16 m_block_terminal_opcode{0};
    /// Per-instruction emitted-ARM footprint for the block being compiled.
    /// Populated only when VITREO_JIT_STATS / VITREO_JIT_DISASM is set; empty
    /// and untouched otherwise. Observation only -- see jit_stats.hpp.
    std::vector<stats::InsnSite> m_stats_insns;

    // ---- Per-category opcode compilation (defined in ops/*.cpp) ----
    bool compile_mov(const DecodedInstruction& instr,
                     u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_mov's opcode groups (ops/mov.cpp). compile_mov dispatches
    /// each opcode to its group, then runs the end-of-block tail.
    void compile_mov_misc(const DecodedInstruction& instr);
    void compile_mov32(const DecodedInstruction& instr, u64 next_rip);
    void compile_mov8(const DecodedInstruction& instr, u64 next_rip);
    void compile_mov16(const DecodedInstruction& instr, u64 next_rip);
    void compile_mov_extend(const DecodedInstruction& instr, u64 next_rip);
    void compile_mov_widen(const DecodedInstruction& instr, u64 next_rip);
    void emit_carry_flag_control(Opcode opcode);

    bool compile_arithmetic(const DecodedInstruction& instr,
                            u64 instr_rip, u64 next_rip, bool is_last);
    /// The ALU lowering families split out of compile_arithmetic (ADR-0006
    /// step 3), compile_<family> in ops/<family>.cpp. Each returns nullopt
    /// when the opcode is not in its family, so compile_arithmetic offers the
    /// instruction to the next family; otherwise true, meaning the lowering
    /// reached its `break`, after which compile_arithmetic runs the
    /// end-of-block tail. The opcode sets are disjoint.
    [[nodiscard]] std::optional<bool> compile_alu32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_alu16(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_alu8(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_alu8's per-family arms (ops/alu8.cpp); each emits the
    /// lowering for an opcode compile_alu8 routed to it.
    void compile_alu8_test(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_add(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_or(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_and(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_sub(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_xor(const DecodedInstruction& instr, u64 next_rip);
    void compile_alu8_cmp(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_adc_sbb(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_adc_sbb's case arms and shared flag helpers (ops/adc_sbb.cpp),
    /// one member per case group, in the dispatcher's order.
    void emit_store_adc_sbb32_operands();
    void emit_narrow_sbb_flags(CpuState::FlagOp flag_op);
    void compile_adc16(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb16(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb8_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb8_rm(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc8_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc8_rm(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc_r32_rm32(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc_rm32_r32(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc32_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb_r32_rm32(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb_rm32_r32(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb32_imm(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_unary(
        const DecodedInstruction& instr, u64 next_rip);
    bool compile_shifts(const DecodedInstruction& instr,
                        u64 instr_rip, u64 next_rip, bool is_last);
    /// A shift, rotate or double shift of memory by a masked count of zero
    /// changes no bit and no flag, yet the processor still writes the operand,
    /// so a read-only page faults
    /// (tools/oracle_probe/shift_zero_count_write_probe.c).
    void emit_memory_rewrite(const Operand& mem, u64 next_rip);
    /// The whole lowering of such an instruction with an immediate count. True
    /// when it was one; false, with nothing emitted, for any other.
    bool emit_shift_memory_by_zero_imm(const DecodedInstruction& instr,
                                       u64 next_rip);
    /// Ends a by-CL lowering: patches the CBZ on the masked count in
    /// W@p count_reg at @p cbz_pos to skip a register form, and to an arm that
    /// writes the operand back for a memory form.
    void finish_shift_by_cl(usize cbz_pos, u8 count_reg, const Operand& dst,
                            u64 next_rip);
    /// The shift/rotate families split out of compile_shifts,
    /// compile_shifts_<family> in ops/shifts_<family>.cpp; the case arms are
    /// the old single switch's, verbatim. nullopt when the opcode is not in
    /// the family, so compile_shifts tries the next; true when its arm
    /// reached break, after which compile_shifts emits the shared is_last
    /// tail exactly as after the old switch.
    [[nodiscard]] std::optional<bool> compile_shifts_rm8(
        const DecodedInstruction& instr, u64 next_rip);
    void compile_shl_rm8_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar_rm8_cl(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_shifts_rm16(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_shifts_rm16's case arms (ops/shifts_rm16.cpp).
    void compile_shr_rm16_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_shr_rm16_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_shl_rm16_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_shl_rm16_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar_rm16_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar_rm16_cl(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_shifts_rotate_narrow(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_shifts_rotate_narrow's case groups (ops/shifts_rotate_narrow.cpp).
    void compile_rotate_rm16_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_rotate_rm16_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_rotate_rm8_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_rotate_rm8_cl(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_shifts_rotate_rm32(
        const DecodedInstruction& instr, u64 next_rip);
    /// OF of an immediate-count ROL/ROR whose `bits`-wide result is in W0,
    /// patched into the rflags copy in X3 and the OF overlay. Called for a
    /// count of one and for a memory destination rotated by more
    /// (rotate_flags.hpp): OF is then the original operand's MSB XOR its bit
    /// bits-2 (ROL) / bit 0 (ROR), read from the result at the positions those
    /// bits rotated to.
    void emit_rotate_of_overlay_w(bool is_rol, u8 bits, u8 count);
    /// ROL/ROR/RCL/RCR with a memory destination store their result before
    /// touching RFLAGS or the CF/OF overlays, so a store that faults leaves
    /// them as they were before the instruction (the interpreter's order).
    /// The flags are packed into W21 first, which survives the store and its
    /// helper call: CF in bit 0 (from bit `cf_bit` of `cf_src`) and, when
    /// `writes_of`, OF in bit 1 (bit `of_hi` XOR bit `of_lo` of `of_src`).
    /// Bits 63:32 stay free for the caller. Clobbers W2 and W4.
    void emit_rotate_flag_pack(u8 cf_src, u8 cf_bit, bool writes_of,
                               u8 of_src, u8 of_hi, u8 of_lo);
    /// emit_rotate_flag_pack for an immediate-count ROL/ROR whose `bits`-wide
    /// result is in X0, with OF read where emit_rotate_of_overlay_w reads it.
    void emit_rotate_imm_flag_pack(bool is_rol, u8 bits, u8 count,
                                   bool writes_of);
    /// After the store: W21's CF/OF into RFLAGS and the overlays. Clobbers
    /// X1, X3 and X4.
    void emit_rotate_flag_commit(bool writes_of);
    /// emit_rotate_flag_commit(true), skipped when bits 63:32 of X21 (the
    /// masked CL count the caller inserted there) are zero: a zero count
    /// leaves the flags alone but still stores the destination.
    void emit_rotate_flag_commit_counted();
    [[nodiscard]] std::optional<bool> compile_shifts_rcl_rcr_rm32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_shifts_rcl_rcr_narrow(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_shifts_shld_shrd(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_shifts_shld_shrd's case arms (ops/shifts_shld_shrd.cpp).
    void compile_shifts_shld_shrd_rm16(const DecodedInstruction& instr,
                                       u64 next_rip);
    void compile_shifts_shld_shrd_rm32(const DecodedInstruction& instr,
                                       u64 next_rip);
    bool compile_mul_div(const DecodedInstruction& instr,
                         u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_mul_div's opcode groups (ops/mul_div.cpp). compile_mul_div
    /// dispatches only its own labels to each and runs the shared block tail
    /// after it returns.
    void compile_mul_div_imul_two_operand(const DecodedInstruction& instr,
                                          u64 next_rip);
    void compile_mul_div_widening_mul(const DecodedInstruction& instr,
                                      u64 next_rip);
    void compile_mul_div_unsigned_divide(const DecodedInstruction& instr,
                                         u64 instr_rip, u64 next_rip);
    void compile_mul_div_signed_divide(const DecodedInstruction& instr,
                                       u64 instr_rip, u64 next_rip);
    bool compile_control(const DecodedInstruction& instr,
                         u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_control's opcode arms (ops/control.cpp), split out as pure
    /// code motion; each returns what its arm returned, except
    /// compile_control_leave: true = the arm reached break, after which
    /// compile_control runs its shared block tail.
    bool compile_control_jcc(const DecodedInstruction& instr,
                             u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_control_loop(const DecodedInstruction& instr,
                              u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_control_jmp_rel(const DecodedInstruction& instr,
                                 u64 next_rip);
    bool compile_control_jmp_rm32(const DecodedInstruction& instr,
                                  u64 instr_rip, u64 next_rip,
                                  bool is_high_addr_mode);
    bool compile_control_call_rel32(const DecodedInstruction& instr,
                                    u64 next_rip, bool is_last,
                                    bool is_high_addr_mode);
    bool compile_control_call_rm32(const DecodedInstruction& instr,
                                   u64 instr_rip, u64 next_rip,
                                   bool is_high_addr_mode);
    bool compile_control_ret(const DecodedInstruction& instr,
                             u64 instr_rip, bool is_high_addr_mode);
    bool compile_control_far(const DecodedInstruction& instr,
                             u64 next_rip, bool is_high_addr_mode);
    bool compile_control_leave(const DecodedInstruction& instr,
                               bool is_high_addr_mode);
    bool compile_stack(const DecodedInstruction& instr,
                       u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_memory_ops(const DecodedInstruction& instr,
                            u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_memory_ops' opcode families, ops/memory_ops_<family>.cpp, split
    /// out of ops/memory_ops.cpp as pure code motion. nullopt = not in this
    /// family, so compile_memory_ops tries the next; false = the family
    /// declines; true = its arm reached break, after which compile_memory_ops
    /// runs the shared block tail exactly as after the old single switch.
    /// Label sets are disjoint.
    [[nodiscard]] std::optional<bool> compile_memory_ops_xchg(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_memory_ops_xchg's larger arms (ops/memory_ops_xchg.cpp).
    void compile_xchg_rm16_r16(const DecodedInstruction& instr, u64 next_rip);
    void compile_xchg_rm32_r32(const DecodedInstruction& instr, u64 next_rip);
    void compile_cmpxchg_rm32_r32(const DecodedInstruction& instr,
                                  u64 next_rip);
    void compile_cmpxchg_rm16_r16(const DecodedInstruction& instr,
                                  u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_memory_ops_cond(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_memory_ops_bt(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_memory_ops_bitscan(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_memory_ops_bitscan's case arms (ops/memory_ops_bitscan.cpp).
    void compile_bitscan_bsf_r16(const DecodedInstruction& instr, u64 next_rip);
    void compile_bitscan_bsf_r32(const DecodedInstruction& instr, u64 next_rip);
    void compile_bitscan_bsr_r16(const DecodedInstruction& instr, u64 next_rip);
    void compile_bitscan_bsr_r32(const DecodedInstruction& instr, u64 next_rip);
    void compile_bitscan_popcnt(const DecodedInstruction& instr, u64 next_rip);
    void compile_bitscan_lzcnt_tzcnt(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_memory_ops_bmi(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_memory_ops_bmi's case groups (ops/memory_ops_bmi.cpp), one
    /// per arm. compile_bmi_rorx returns false where its arm declined.
    void compile_bmi_pdep_pext(const DecodedInstruction& instr, u64 next_rip);
    void compile_bmi_andn(const DecodedInstruction& instr, u64 next_rip);
    void compile_bmi_bls(const DecodedInstruction& instr, u64 next_rip);
    void compile_bmi_bzhi(const DecodedInstruction& instr, u64 next_rip);
    void compile_bmi_bextr(const DecodedInstruction& instr, u64 next_rip);
    void compile_bmi_shiftx(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_bmi_rorx(const DecodedInstruction& instr,
                                        u64 next_rip);
    void compile_bmi_mulx(const DecodedInstruction& instr, u64 next_rip);
    bool compile_string_ops(const DecodedInstruction& instr,
                            u64 instr_rip, u64 next_rip, bool is_last);
    /// REP MOVS/STOS: native element loop when ECX <= 64, else existing helper.
    /// Overlap is handled by walking in DF order. SMC uses emit_guest_store.
    void emit_rep_movs_stos_or_helper(u32 elem_sz, bool is_stos, u32 helper_off);
    /// compile_string_ops' per-opcode-family arms (ops/string_ops.cpp). The
    /// bool forms return false where the arm declines the instruction.
    void emit_string_default_base(SegReg segment);
    void compile_string_stos(const DecodedInstruction& instr);
    void compile_string_lods(const DecodedInstruction& instr);
    void compile_string_movsb(const DecodedInstruction& instr);
    void compile_string_movsw(const DecodedInstruction& instr);
    [[nodiscard]] bool compile_string_cmps(const DecodedInstruction& instr);
    void compile_string_movsd_str(const DecodedInstruction& instr);
    [[nodiscard]] bool compile_string_scas(const DecodedInstruction& instr);
    /// Native arithmetic body. compile_fpu wraps this with the precision
    /// control guard; nothing else should call it directly.
    bool compile_fpu_native(const DecodedInstruction& instr,
                            u64 instr_rip, u64 next_rip, bool is_last);
    /// The x87 lowering families split out of compile_fpu_native (ADR-0006),
    /// compile_fpu_<family> in ops/fpu_<family>.cpp. Each returns nullopt
    /// when the opcode is not in its family, so compile_fpu_native offers the
    /// instruction to the next family and finally to the jit_fpu_op helper
    /// call; otherwise the lowering's own result. The opcode sets are
    /// disjoint.
    [[nodiscard]] std::optional<bool> compile_fpu_control(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_control's per-opcode lowerings (ops/fpu_control.cpp),
    /// split out as pure code motion; compile_fpu_control keeps the opcode
    /// and operand checks and calls one of these, each returning true.
    bool compile_fpu_emms(const DecodedInstruction& instr, u64 next_rip,
                          bool is_last);
    bool compile_fpu_ffree(const DecodedInstruction& instr, u64 next_rip,
                           bool is_last);
    bool compile_fpu_fnstsw_ax(const DecodedInstruction& instr, u64 next_rip,
                               bool is_last);
    bool compile_fpu_fldcw(const DecodedInstruction& instr, u64 next_rip,
                           bool is_last);
    bool compile_fpu_fnstcw(const DecodedInstruction& instr, u64 next_rip,
                            bool is_last);
    bool compile_fpu_fninit(const DecodedInstruction& instr, u64 next_rip,
                            bool is_last);
    /// FNSTENV / FLDENV.
    bool compile_fpu_env(const DecodedInstruction& instr, u64 next_rip,
                         bool is_last);
    /// FNSAVE / FRSTOR.
    bool compile_fpu_save_restore(const DecodedInstruction& instr,
                                  u64 next_rip, bool is_last);
    /// FNOP / FWAIT.
    bool compile_fpu_nop_wait(const DecodedInstruction& instr, u64 next_rip,
                              bool is_last);
    bool compile_fpu_fnclex(const DecodedInstruction& instr, u64 next_rip,
                            bool is_last);
    /// FINCSTP / FDECSTP.
    bool compile_fpu_incdec_top(const DecodedInstruction& instr, u64 next_rip,
                                bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_stack(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_stack's per-family bodies (ops/fpu_stack.cpp): FLD/FST/
    /// FSTP ST(i), FXCH ST(i), the constant pushes, FCMOVcc. The dispatcher
    /// checks the opcode and operand before calling one.
    void compile_fpu_stack_sti_move(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void compile_fpu_stack_fxch(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void compile_fpu_stack_const(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void compile_fpu_stack_fcmov(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_load(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_load's per-opcode lowerings (ops/fpu_load.cpp); called
    /// only after it matched the opcode and a memory operand.
    bool compile_fpu_load_m64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_load_m32(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_load_fild_m16_m32(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_load_m80(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_store(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_store's per-form lowerings (ops/fpu_store.cpp); called
    /// only once compile_fpu_store has matched the opcode and a memory
    /// operand. Each always returns true.
    bool compile_fpu_store_m64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_store_m32(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_store_m80(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    bool compile_fpu_store_int(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// After a native x87 FADD/FSUB/FMUL/FDIV/FSQRT body computed D0 in
    /// binary64: under FCW.PC = 24, round D0 to a 24-bit significand (or
    /// mark it for the helper when the result leaves the binary32 normal
    /// range). Clobbers W2/W4 and S0 only.
    void emit_x87_pc24_narrow_d0();
    [[nodiscard]] std::optional<bool> compile_fpu_arith_reg(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_arith_mem(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_arith_mem's two bodies (ops/fpu_arith_mem.cpp): the
    /// m32real and the m64real forms, called once the opcode and memory
    /// operand matched; the caller returns true.
    void compile_fpu_arith_m32_mem(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void compile_fpu_arith_m64_mem(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_arith_int(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_math(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_math's per-opcode-group bodies (ops/fpu_math.cpp), split
    /// out as pure code motion: the jit_fpu_math helper call, FCHS/FABS,
    /// FSQRT and FRNDINT. Each emits its block tail when is_last.
    void emit_fpu_math_helper_call(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void emit_fpu_sign_bit_op(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void emit_fpu_sqrt(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void emit_fpu_frndint(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_fpu_compare(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_fpu_compare's arms (ops/fpu_compare.cpp): FXAM, the FCOM/
    /// FICOM/FTST status-word family and FCOMI/FUCOMI(P) ST(i). Each
    /// emits its whole lowering and returns true.
    bool compile_fpu_fxam(u64 next_rip, bool is_last);
    bool compile_fpu_fcom(const DecodedInstruction& instr,
                          u64 next_rip, bool is_last);
    bool compile_fpu_fcomi(const DecodedInstruction& instr,
                           u64 next_rip, bool is_last);

    bool compile_fpu(const DecodedInstruction& instr,
                     u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_sse(const DecodedInstruction& instr,
                     u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_sse's steps (ops/sse.cpp), split out as pure code motion:
    /// the VEX.256 full-width move (the emitter returns false having
    /// emitted nothing, and the compile step then routes or declines),
    /// VEX.256 VPMADDWD m256 and VPSHUFB reg, the VEX.128 bridge with its
    /// NDD shift-by-imm and VMOVSS/VMOVSD arms, and the CRC32 body (the
    /// caller keeps the CRC32 block tail).
    bool emit_sse_vex256_full_width_move(const DecodedInstruction& instr,
                                         u64 instr_rip, u64 next_rip);
    bool compile_sse_vex256_full_width_move(const DecodedInstruction& instr,
                                            u64 instr_rip, u64 next_rip,
                                            bool is_last);
    bool compile_sse_vex256_pmaddwd_mem(const DecodedInstruction& instr,
                                        u64 next_rip, bool is_last);
    bool compile_sse_vex256_pshufb(const DecodedInstruction& instr,
                                   u64 next_rip, bool is_last);
    bool compile_sse_vex_bridge(const DecodedInstruction& instr,
                                u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_sse_vex_ndd_shift(const DecodedInstruction& instr,
                                   u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_sse_vex_movss_movsd(const DecodedInstruction& instr,
                                     u64 next_rip, bool is_last);
    void emit_sse_crc32(const DecodedInstruction& instr,
                        u64 instr_rip, u64 next_rip);
    /// One 64-bit guest store of XMM `xmm`'s low (half 0) or high (half 1)
    /// quadword to `dst` (MOVSD/MOVLPS/MOVLPD/MOVHPS/MOVHPD m64, xmm).
    bool emit_xmm_qword_store(u8 xmm, unsigned half,
                              const DecodedInstruction& instr,
                              const Operand& dst, u64 next_rip);
    bool compile_sse_minmax(const DecodedInstruction& instr,
                           u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_sse_minmax's steps (ops/sse_minmax.cpp), in the order it runs
    /// them. SseMinMaxShape is defined there.
    struct SseMinMaxShape;
    void emit_sse_minmax_stage_memory(const DecodedInstruction& instr,
                                      bool scalar, bool pd, unsigned halves,
                                      u32 staging, u64 instr_rip, u64 next_rip);
    void emit_sse_minmax_native(const SseMinMaxShape& shape,
                                std::vector<usize>& to_interp_cbnz,
                                std::vector<usize>& to_lanes_cbnz,
                                std::vector<usize>& to_lanes_cbz);
    void emit_sse_minmax_lane_arm(const SseMinMaxShape& shape);
    bool compile_locked(const DecodedInstruction& instr,
                        u64 instr_rip, u64 next_rip, bool is_last);
    /// compile_locked's opcode families, ops/locked_<family>.cpp, split out of
    /// ops/memory_ops.cpp as pure code motion, with the same nullopt / false /
    /// true contract as compile_memory_ops' families above. compile_locked
    /// keeps the LOCK_DIAG preamble, the unsupported-opcode diagnostic and the
    /// pending-raise/is_last tail. Label sets are disjoint.
    [[nodiscard]] std::optional<bool> compile_locked_rmw32(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_locked_rmw32's case arms (ops/locked_rmw32.cpp). A bool result
    /// of false is the arm's `return false`; true is its `break`.
    void emit_locked32_ea(u8 dst_arm_reg, const MemoryOperand& mem,
                          u64 next_rip);
    [[nodiscard]] bool compile_locked32_inc(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_locked32_dec(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_locked32_xadd(const DecodedInstruction& instr,
                                             u64 next_rip);
    [[nodiscard]] bool compile_locked32_cmpxchg32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_locked32_cmpxchg8(
        const DecodedInstruction& instr, u64 next_rip);
    void compile_locked32_cmpxchg8b(const DecodedInstruction& instr,
                                    u64 next_rip);
    void compile_locked32_cmpxchg16b(const DecodedInstruction& instr,
                                     u64 next_rip);
    [[nodiscard]] bool compile_locked32_xchg(const DecodedInstruction& instr,
                                             u64 next_rip);
    [[nodiscard]] bool compile_locked32_or_and_add_sub(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_locked32_adc_sbb(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_locked32_xor(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_locked32_not(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_locked32_neg(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_locked_rmw64(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_locked_narrow(
        const DecodedInstruction& instr, u64 next_rip);

    /// Native LOCK read-modify-write (ops/native_lock.cpp). The fast path is
    /// one FEAT_LSE atomic on the guest-base window, bracketed by the reader
    /// side of the LockPrefixGuard protocol; every case it cannot take branches
    /// to the form's existing helper sequence, which the caller emits right
    /// after it. Flags always end up in CpuState memory on both paths.
    enum class NativeLockKind : u8 {
        Add, Sub, Or, And, Xor, Xadd, Inc, Dec, Xchg, Cmpxchg,
    };
    struct NativeLockSite {
        bool active{false};
        /// Branches to the helper path: position, register, and X-width.
        struct SlowBranch { usize pos; u8 reg; bool wide; };
        std::vector<SlowBranch> to_slow;
        usize to_standdown{0};
        usize to_done{0};
    };
    /// Emits the fast path and, on success, leaves the emitter at the start
    /// of the helper path (the caller's existing sequence). Returns false and
    /// emits nothing when the native form does not apply.
    bool emit_native_lock_rmw(NativeLockSite& site, NativeLockKind kind,
                              int width, const MemoryOperand& mem,
                              u64 next_rip, const Operand* src);
    /// After the caller's helper sequence: point the fast path's exit here.
    void join_native_lock(NativeLockSite& site);

    /// 64-bit native codegen -- covers REX.W variants of MOV/ALU/LEA/PUSH/POP
    /// /MOVZX/MOVSX/MOVSXD/INC/DEC/NEG/NOT. Returns true if the opcode was
    /// natively handled, false if the caller should fall back to the
    /// universal interpreter-delegate path.
    bool compile_64bit(const DecodedInstruction& instr,
                       u64 instr_rip, u64 next_rip, bool is_last);

    /// Native ARM64 codegen for the hot MMX opcodes (MOVD/MOVQ/PMULUDQ/
    /// PSRLQ/PSLLQ). Mode-independent -- MMX semantics don't change with
    /// REX -- but memory operands use 64-bit-safe addressing, so this is
    /// wired into the 64-bit path. Returns false for any opcode it does
    /// not handle, so the caller falls back to the interpreter delegate.
    bool compile_mmx(const DecodedInstruction& instr,
                     u64 instr_rip, u64 next_rip, bool is_last);

    /// compile_mmx opcode groups (ops/mmx64.cpp). Each emits one handled
    /// opcode and returns true, or returns false (caller falls back) without
    /// the shared MMX-enter / block tail, which compile_mmx emits itself.
    bool compile_mmx_moves(const DecodedInstruction& instr,
                           u64 instr_rip, u64 next_rip);
    bool compile_mmx_pmuludq_shiftq_imm(const DecodedInstruction& instr,
                                        u64 instr_rip, u64 next_rip);
    bool compile_mmx_arith_logic_pack(const DecodedInstruction& instr,
                                      u64 instr_rip, u64 next_rip);
    bool compile_mmx_shift_imm_wd(const DecodedInstruction& instr,
                                  u64 instr_rip, u64 next_rip);
    bool compile_mmx_shift_by_mm(const DecodedInstruction& instr,
                                 u64 instr_rip, u64 next_rip);
    bool compile_mmx_minmax_sat_mul(const DecodedInstruction& instr,
                                    u64 instr_rip, u64 next_rip);
    bool compile_mmx_shuffle_insert(const DecodedInstruction& instr,
                                    u64 instr_rip, u64 next_rip);
    bool compile_mmx_ssse3(const DecodedInstruction& instr,
                           u64 instr_rip, u64 next_rip);
    bool compile_mmx_maskmovq(const DecodedInstruction& instr,
                              u64 instr_rip, u64 next_rip);

    /// Emit direct ARMv8 SHA-256 message-schedule code for the register-source
    /// forms of x86 SHA256MSG1/SHA256MSG2, replacing the `jit_sse_op` helper
    /// dispatch. Returns false when the form must stay on the helper (memory
    /// source, unreachable XMM save-area offset, or an unhandled opcode); the
    /// caller then emits its existing helper sequence unchanged.
    bool emit_sha256_msg_direct(Opcode opcode, u8 dst_xmm, u8 src_xmm);

    /// Emit direct ARMv8 FEAT_AES code for x86 AESENC/AESENCLAST/AESDEC/
    /// AESDECLAST/AESIMC, replacing the `jit_sse_op` helper dispatch, in both
    /// the register-source and memory-source forms. Returns false when the
    /// form must stay on the helper (host without FEAT_AES, an unhandled
    /// opcode, an unreachable XMM save-area offset, or a memory source in a
    /// memory configuration with no validated inline 128-bit vector load);
    /// the caller then emits its existing helper sequence unchanged.
    /// Emits nothing on a false return.
    bool emit_aes_direct(const DecodedInstruction& instr, u64 next_rip);

    // Begin -- crypto lowerings on ARMv8 FEAT_AES/SHA1/SHA256/PMULL.
    /// Stage the xmm2/m128 operand `src` of a 128-bit crypto instruction into
    /// V<vreg>: LDR Q from the XMM slot, or a validated guest m128 load (with
    /// the legacy 16-byte alignment #GP) that faults before any XMM write.
    /// Must be the first emission of its caller. Emits nothing and returns
    /// false when no inline load exists for this configuration.
    bool emit_crypto_src128(u8 vreg, const DecodedInstruction& instr,
                            const Operand& src, u64 next_rip);
    /// Entry point from compile_sse_crypto; false (nothing emitted) when
    /// VITREO_WS3=0, a lane split, or a per-family decline.
    bool emit_crypto_direct(const DecodedInstruction& instr, u64 next_rip);
    bool emit_sha256_direct(const DecodedInstruction& instr, u64 next_rip);
    bool emit_sha1_direct(const DecodedInstruction& instr, u64 next_rip);
    bool emit_pclmul_direct(const DecodedInstruction& instr, u64 next_rip);
    bool emit_aes_keygen_direct(const DecodedInstruction& instr, u64 next_rip);

    /// ROUNDSS/ROUNDSD (Intel SDM Vol. 2) lowered inline: scalar FRINT*,
    /// MXCSR.PE/IE, and the DEST[127:32|64] merge from `src1_xmm` (the
    /// destination itself for the legacy form, VEX.vvvv for the VEX form,
    /// which also zeroes YMM[255:128] when `zero_upper`). Emits nothing and
    /// returns false when a CpuState offset is out of reach.
    bool emit_round_scalar(const DecodedInstruction& instr, u64 next_rip,
                           u8 src1_xmm, bool zero_upper);

    /// MXCSR |= flag, through REG_SCRATCH2/REG_SCRATCH3. NZCV untouched.
    void emit_mxcsr_or_flag(u32 flag);

    /// Branches past `emit_mxcsr_or_flag(MXCSR_IE)` unless lane 0 of V1
    /// holds a signalling NaN of the given width (exponent all ones, quiet
    /// bit clear, payload non-zero). Clobbers REG_SCRATCH0/2/3, no NZCV.
    void emit_round_ie_if_snan_lane0(bool dbl);

    /// Emit an SMC-guarded linear store of `width` bytes (1/2/4/8): if the
    /// guest page has compiled code, route through the write helper (which
    /// drives notify_executable_write); otherwise store inline at
    /// linear_base+addr. Only valid when the linear model is active.
    /// Linear store with SMC/span probe. When `esp_frame_disp >= 0`, the
    /// inline path uses `STR [esp_frame, #disp]` (probe still uses guest EA).
    void emit_linear_store(u8 src_arm_reg, u8 addr_arm_reg, int width,
                           i32 esp_frame_disp = -1);
    /// Check-byte lowering of the above, used whenever the reservation carries
    /// a per-host-page check map (`m_cfg.linear32_check_map`). One LDRB of that
    /// byte answers "does this page hold translated code or belong to a live
    /// MEM_WRITE_WATCH allocation"; anything set takes the cold helper, which
    /// performs the write, the SMC notify and the write-watch record.
    void emit_linear_store_checked(u8 src_arm_reg, u8 addr_arm_reg, int width,
                                   i32 esp_frame_disp = -1);
    /// Store W10 at linear_base + zext(W9), `width` bytes, honouring the TSO
    /// mode. Shared by the fast path and the cold stub's warm half.
    void emit_linear_store_body(int width);
    /// Does a `width`-byte 32-bit store ask only its first byte's check byte
    /// and leave a crossing into the next page to its release store's
    /// alignment fault (linear_fault.hpp, kTsoCrossingVariantWords)?
    [[nodiscard]] bool linear32_store_crosses_by_fault(int width) const noexcept;
    /// That site's crossing variant, laid out right before its stub's entry.
    void cold_linear_emit_crossing_variant(const ColdLinearStoreStub& s);
    /// True when a 32-bit guest store lowers to the NZCV-clean check-byte
    /// sequence, so the guest flags can be saved in its cold stub instead of
    /// around every inline store.
    [[nodiscard]] bool linear32_store_is_nzcv_clean() const noexcept;

    /// True when a 64-bit guest STORE lowers through `emit_linear64_store`,
    /// whose whole sequence -- MOV/ADD/ORR/LSR, the CBNZ range guard, the
    /// LDRB/CBNZ check byte, and STR/STLR -- contains no instruction that
    /// writes NZCV. The inline MRS/STR + LDR/MSR pair is then pure waste on
    /// every execution, and `ColdMemStub::spill_nzcv` pays it only on the
    /// rarely-taken helper path, exactly as the 32-bit check-byte store does.
    ///
    /// Deliberately NOT true for the region path: `emit_x64_region_store`
    /// bounds-checks with SUBS and genuinely destroys the guest flags.
    [[nodiscard]] bool linear64_store_is_nzcv_clean() const noexcept;

    /// Mark guest page(s) dirty when a write-watch region is live.
    /// `addr_wreg` is the 32-bit guest address; `last_byte` is width-1.
    void emit_mark_write_watch(u8 addr_wreg, u32 last_byte);

    /// Load MMX register MMn's 64-bit mantissa into an ARM64 X register.
    void emit_load_mm(u8 dst_arm_reg, u8 mm_reg);

    /// Store an ARM64 X register into MMX register MMn, replicating
    /// FpuState::set_mm exactly: write the mantissa AND set the x87
    /// exponent/sign halfword to 0xFFFF (the "MMX in use" tag).
    /// Clobbers REG_SCRATCH3 and REG_EA_TMP for address/tag scratch.
    void emit_store_mm(u8 src_arm_reg, u8 mm_reg);

    /// `ir_emit_snapshot_block`'s steps (ir_emit_snapshot.cpp): the state they
    /// share, the per-op phases, and one lowering per IR op or op group.
    struct IrSnapshotDeferredRecord;
    struct IrSnapshotEmitState;
    struct IrSnapshotOp;
    void ir_snap_adopt_flag_recovery();
    [[nodiscard]] bool ir_snap_exit_record_operand_safe(
        IrSnapshotEmitState& s,
        const ir::Inst& def,
        u32 k);
    [[nodiscard]] static bool ir_snap_record_source_imm(
        const IrSnapshotEmitState& s, IrSnapshotOp& o);
    [[nodiscard]] static bool ir_snap_flags_read_later(
        const IrSnapshotEmitState& s, usize at, ir::ValueId flags);
    void ir_snap_publish_record(const IrSnapshotDeferredRecord& r);
    void ir_snap_flush_pending_record(IrSnapshotEmitState& s);
    void ir_snap_make_record(const ir::FlagRecoveryPlan& p);
    void ir_snap_settle_owed_record(IrSnapshotEmitState& s);
    void ir_snap_store_recipe_operands(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_remat(IrSnapshotEmitState& s, u8 dst, ir::ValueId value);
    bool ir_snap_emit_const_bitmask(u8 dst, u64 bits, bool wide);
    void ir_snap_spill_base();
    [[nodiscard]] bool ir_snap_forwardable_host(u8 host);
    void ir_snap_note_const_address(IrSnapshotEmitState& s, const ir::Inst& access);
    void ir_snap_predict_lazy_kind(IrSnapshotEmitState& s, usize reader_at);
    void ir_snap_exit_to(u64 target, LinkEdge edge);
    /// One constant edge out of the block, its record (Ir32EmitState::
    /// link_miss) stored where the edge is not linked.
    void ir32_exit_to(const Ir32EmitState& st, u64 target, LinkEdge edge);
    void ir_snap_loop_back(u64 target);
    [[nodiscard]] bool ir_snap_may_loop(u64 target) const;
    void ir_snap_begin_self_loop(IrSnapshotEmitState& s);
    void ir_snap_emit_loop_jcc(IrSnapshotEmitState& s, IrSnapshotOp& o);
    [[nodiscard]] LinkMissFlags ir_snap_take_link_miss(IrSnapshotEmitState& s, int arm);
    void ir_snap_patch_exit(usize branch_pos, int arm, usize target_pos);
    void ir_snap_bind_join(IrSnapshotEmitState& s, u64 rip);
    void ir_snap_flush_cold_exits(IrSnapshotEmitState& s);
    void ir_snap_guard_pending_record(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_select_imm12(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_place_operands(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_place_result(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_jmp(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_jmp_indirect(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_cond_exit(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_jcc(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_gpr_read(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_lea(IrSnapshotOp& o);
    void ir_snap_emit_zext(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_sext(IrSnapshotOp& o);
    void ir_snap_emit_load(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_store(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_add(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_sub(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_and(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_shift(IrSnapshotOp& o);
    // ---- XMM homes and vector lowerings (ir_emit_snapshot_vector.cpp) ----
    /// The cold stubs, alignment checks and cold arms that existed before an op, so the
    /// ones it adds can be told to store the dirty XMM homes first.
    struct IrXmmAccessMark { usize stubs; usize checks; usize arms; usize fields; };
    void ir_snap_xmm_begin_block(IrSnapshotEmitState& s, const BasicBlock& block);
    /// Store what this instruction must find in CpuState, and record what its
    /// hardware faults have to restore from the homes.
    void ir_snap_xmm_begin_instruction(IrSnapshotEmitState& s, usize first_op,
                                       u64 rip, u32 recorded);
    [[nodiscard]] IrXmmAccessMark ir_snap_xmm_before_op(IrSnapshotEmitState& s,
                                                        const IrSnapshotOp& o);
    void ir_snap_xmm_after_op(IrSnapshotEmitState& s, const IrSnapshotOp& o,
                              const IrXmmAccessMark& mark);
    /// Store the dirty homes in @p mask; they stay live.
    void ir_snap_xmm_store(IrSnapshotEmitState& s, u16 mask);
    void ir_snap_xmm_load(IrSnapshotEmitState& s, u16 mask);
    void ir_snap_xmm_begin_loop(IrSnapshotEmitState& s);
    /// Forget every home (a helper may have clobbered them).
    void ir_snap_xmm_drop(IrSnapshotEmitState& s);
    /// `emit_eval_lazy_condition`, which may call its helper on the hot path.
    void ir_snap_xmm_lazy_condition(IrSnapshotEmitState& s, u8 cc);
    void ir_snap_emit_vector_op(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_access(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_int(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_scalar_move(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_unary_fn(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_fma_lane(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_binary_fn(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_lane_fn(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_to_gpr(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_from_gpr(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_vector_flags(IrSnapshotEmitState& s, IrSnapshotOp& o);
    /// MIN/MAX take their unmasked-exception form from the interpreter: one
    /// test of MXCSR.IM/DM per block entry, for a block that has any.
    void emit_ir_minmax_mask_guard(const BasicBlock& block);
    [[nodiscard]] static bool ir_block_has_minmax(const ir::IrBlock& block) noexcept;
    void ir_snap_emit_rotate(IrSnapshotOp& o);
    void ir_snap_emit_select(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_divide(IrSnapshotOp& o);
    void ir_snap_emit_count_bits(IrSnapshotOp& o);
    void ir_snap_emit_atomic_rmw(IrSnapshotOp& o);
    void ir_snap_emit_flags_image(IrSnapshotOp& o);
    void ir_snap_emit_flags_install(IrSnapshotOp& o);
    void ir_snap_emit_eval_cc(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_set_cf_of(IrSnapshotOp& o);
    void ir_snap_emit_add_carry(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_def_flags_image(IrSnapshotOp& o);
    void ir_snap_emit_shift64_cl_carry(CpuState::FlagOp record, u8 original,
                                       u8 count);
    void ir_snap_emit_def_flags(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_gpr_write(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_lower_op(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_finish_gpr_write(IrSnapshotEmitState& s, IrSnapshotOp& o);
    void ir_snap_emit_op(
        IrSnapshotEmitState& s,
        const ir::Inst& in,
        usize at,
        u64 rip,
        u32 recorded);
    void ir_snap_emit_instruction(
        IrSnapshotEmitState& s,
        const BasicBlock& block,
        u32 index,
        usize& op,
        u64& rip);
