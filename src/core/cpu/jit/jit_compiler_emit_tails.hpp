// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_emit_tails.hpp
/// @brief Address formation, RIP and epilogue exits, linked tails, the clobber-contract test hook, sub-dispatch families and block tails.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_emit_tails.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

    /// Emit: compute effective address for a memory operand into Xt.
    /// When include_segment_base is false, FS/GS segment base is not applied
    /// (required for LEA semantics).
    void emit_compute_ea(u8 dst_arm_reg, const MemoryOperand& mem,
                         u64 rip_val, bool include_segment_base = true);

    /// 32-bit EA into `scratch`, or the live pin when the address *is* that
    /// pin (`[ebx]` / `[edx]`). Callers must not write the returned pin.
    u8 emit_addr32(u8 scratch, const MemoryOperand& mem, u64 rip_val,
                   bool include_segment_base = true);

    /// `[esp+disp]` 32-bit load via a pinned host frame. `disp` must be a
    /// non-negative 4-byte-aligned unsigned LDR offset. False = use EA.
    bool try_esp_disp_load32(u8 dst_arm_reg, const MemoryOperand& mem);

    /// `[esp+disp]` 32-bit store: full SMC/span probe on the guest address,
    /// then `STR` through the live ESP host frame when the store is inline.
    bool try_esp_disp_store32(u8 src_arm_reg, const MemoryOperand& mem);

    /// 64-bit variant -- full 64-bit EA. Used by 64-bit guest codegen where
    /// RIP-relative or large displacements may not fit in 32 bits.
    void emit_compute_ea64(u8 dst_arm_reg, const MemoryOperand& mem,
                           u64 rip_val, bool include_segment_base = true);
    /// Like emit_compute_ea64, but a pinned `[reg]` or `[reg+disp]` with no
    /// index or segment override stays off the X4 scratch: zero disp returns
    /// the pin, and an ARM64-encodable disp forms the EA in X9.
    u8 emit_ea64(u8 dst_arm_reg, const MemoryOperand& mem, u64 rip_val,
                 bool include_segment_base = true);

    /// Fold a BT/BTS/BTR/BTC bit-string byte offset into a computed effective
    /// address, at the block's address width.
    void emit_add_bit_base_offset(u8 ea_reg, u8 byte_off_reg);

    /// Publish a BT/BTS/BTR/BTC tested bit (0/1 in `bit_reg`) as CF.
    void emit_bt_write_cf(u8 bit_reg);
    /// The same in front of the write-back: an instruction that `stores` keeps
    /// the bit for emit_bt_cf_after_store, which every store to memory needs.
    void emit_bt_cf_before_write(u8 bit_reg, bool stores);
    void emit_bt_cf_after_store(u8 bit_reg);

    /// Emit: update RIP to a new guest address
    void emit_update_rip(u64 new_rip);

    /// Publish the current instruction's RIP (m_diagnostic_instruction_rip)
    /// through `scratch` ahead of an inline BLR to a checked guest-memory
    /// helper. The helper raises with CpuState.rip as the faulting RIP and
    /// does not set it (jit_raise_access_violation); a cold memory stub
    /// publishes its own, an inline helper call does not.
    void emit_publish_rip_for_raising_helper(u8 scratch);

    /// Return to the dispatcher if a guest-memory helper raised an exception.
    /// @p flag_in_w16: the callee already left pending_raise.active in W16.
    void emit_exit_if_pending_raise(bool restore_spilled_nzcv = false,
                                    u8 spilled_nzcv_kind = 0xFF,
                                    bool flag_in_w16 = false);

    /// Emit: epilogue -- return to dispatcher. Flags leave in the lazy record
    /// alone; host NZCV never crosses a block boundary.
    void emit_epilogue(JitExecResult result);

    /// DIAGNOSTIC: emit `MOVZ W3, #reason; STR W3, [X20, #exit_reason]` on a
    /// path that is about to return to the C++ dispatcher. Emits NOTHING
    /// unless jit_exit_stats_enabled(). Both instructions are flag-neutral,
    /// so a tail that carries live PSTATE into emit_shared_continue_exit()
    /// stays correct. W3 is dead on every call site (see the definition in
    /// stage_b1_inline_block_link.cpp).
    void emit_exit_reason(JitExitReason reason);

    /// DIAGNOSTIC: emit `LDR W3,[X20,#off]; ADD W3,W3,#1; STR W3,[X20,#off]`
    /// for one of the JitContext linked-tail hit counters. Emits NOTHING
    /// unless jit_exit_stats_enabled(). Flag-neutral (plain ADD, not ADDS).
    /// `field_off` must be `offsetof(JitContext, <counter>)`.
    void emit_link_hit_counter(u32 field_off);

    /// Emit the BlockCache L1 index of the guest address in `src` into `dst`.
    ///
    /// The one place the emitted form of BlockCache::l1_set_of() lives. Every
    /// L1 probe tail must go through this: the C++ lookup and the emitted
    /// probe indexing a slot differently would send a hop into the wrong
    /// block, and there are four probe sites to keep in step. `src` is left
    /// untouched, and `dst` may equal `src`.
    void emit_l1_index(u8 dst, u8 src);
    /// `dst` = way 0 of the set that emit_l1_index() left in `set`.
    void emit_l1_set_address(u8 dst, u8 base, u8 set);
    /// Load the thread's L1 table base into `base`.
    [[nodiscard]] static u32 l1_load_word(u8 base) noexcept;
    /// Discard every native guest-CALL continuation frame by restoring SP to
    /// JitContext::native_sp_base, leaving the dispatcher LR frame on top.
    /// Emitted on every dispatcher exit of a native-CALL/RET block.
    void emit_discard_native_call_frames();
    /// The x64 call landing pad (kNativeCallFrameSize frame ABI in
    /// jit_context.hpp), emitted directly before the linked entry; sets
    /// m_call_entry_pos.
    void emit_native_call_landing_pad();
    /// RET with the popped guest RIP in `target_reg`: return natively when the
    /// top host frame is this chain's continuation for exactly that RIP,
    /// falling through otherwise. Emits nothing unless native CALL/RET is on.
    void emit_native_ret_check(u8 target_reg);

    /// Stage B1: emit an inline-L1-lookup tail that re-enters compiled
    /// code at `target` without returning to the dispatcher.  On L1
    /// miss / start_addr mismatch / null compiled_code, falls through to
    /// the standard `emit_epilogue(Continue)` path.  Caller must have
    /// already called `emit_update_rip(target)` (so the fallback path
    /// communicates the correct next guest IP).
    /// Returns true if the linked tail was emitted (in which case the
    /// caller MUST NOT also call emit_epilogue), false otherwise.
    /// The successor takes its flags from the lazy record: host NZCV means
    /// nothing at a block's entry.
    /// `edge` names the constant-successor class of this tail. Anything but
    /// LinkEdge::None additionally emits a direct-link patch slot when that
    /// class is enabled in link_edge_mask(); the L1 tail below is unchanged
    /// either way, so a disabled class costs nothing and changes nothing.
    bool emit_linked_tail_continue(u64 target,
                                  LinkEdge edge = LinkEdge::None);
    /// emit_linked_tail_continue's unlinked path after its slot: X0 = @p
    /// target (unless already live) and the branch to the block's shared
    /// (carry, backward) cont-tail stub, or that stub's body inline.
    void emit_cont_tail_site(u64 target, bool backward_edge);

    /// **The lazy-flag publication's clobber contract.**
    ///
    /// `emit_lazy_flag_store_raw` and its two wrappers write ONLY X3
    /// (REG_SCRATCH3) besides the CpuState slots they publish. Callers rely on
    /// that: `shifts.cpp` and `mul_div.cpp` compute a value into a scratch and
    /// publish immediately, so a wider clobber destroys it.
    ///
    /// This is not documentation. Widening the set was tried -- REG_SCRATCH4,
    /// to pair flag_src/flag_dst into one STP -- and it destroyed the CF/OF
    /// `shifts.cpp` had parked there, diverging from the interpreter on every
    /// Sh{l,r}Rm{8,16}By1_CarryOut and SarRm{8,16}Imm8 parity test. The set is
    /// asserted against the emitted words by
    /// `JitClobberContract.LazyFlagPublicationWritesOnlyItsDeclaredScratch`,
    /// so widening it now fails at the emitter rather than in a distant
    /// parity test -- and changing this constant is the visible act that says
    /// "every publication site must be re-audited".
public:
    static constexpr u32 kLazyFlagStoreClobbers = 1u << 3;  // X3 only

    /// Test hook: run one emitter into a fresh buffer and hand back its words,
    /// so a test can check which registers it writes against the contract
    /// declared beside it. See ADR-0006.
    enum class TestEmitter : u8 {
        LazyFlagStoreNarrow,
        LazyFlagStoreWide,
        SetLazyFlagsPreserveCf,
        ClearCfOverlay,
    };
    [[nodiscard]] std::vector<u32> emit_for_test(TestEmitter which);

private:
    /// 64-bit shifts and rotates, plus the 16/32-bit forms that appear inside
    /// a 64-bit block. nullopt when the opcode is neither, so `compile_64bit`
    /// continues into its own switch. Split out of compile_64bit; ADR-0006.
    [[nodiscard]] std::optional<bool> compile_shifts64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);

    /// compile_shifts64's cases, one per opcode form (ops/shifts64.cpp).
    /// Each emits its instruction; compile_shifts64 runs the block tail.
    void compile_shl64_by1(const DecodedInstruction& instr, u64 next_rip);
    void compile_shl64_imm8(const DecodedInstruction& instr, u64 next_rip);
    void compile_shl64_cl(const DecodedInstruction& instr, u64 next_rip);
    /// The by-CL SHL/SHR/SAR m64 store, emitted before their flag commit
    /// so a faulting store leaves the flags untouched.
    void emit_shift64_store_first(const MemoryOperand& mem, u64 next_rip);
    void compile_shr64_by1(const DecodedInstruction& instr, u64 next_rip);
    void compile_shr64_imm8(const DecodedInstruction& instr, u64 next_rip);
    void compile_shr64_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar64_by1(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar64_imm8(const DecodedInstruction& instr, u64 next_rip);
    void compile_sar64_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_shld_shrd64(const DecodedInstruction& instr, u64 next_rip);
    void compile_rol64_by1(const DecodedInstruction& instr, u64 next_rip);
    void compile_rol64_imm8(const DecodedInstruction& instr, u64 next_rip);
    void compile_rol64_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_ror64_by1(const DecodedInstruction& instr, u64 next_rip);
    void compile_ror64_imm8(const DecodedInstruction& instr, u64 next_rip);
    void compile_ror64_cl(const DecodedInstruction& instr, u64 next_rip);
    void compile_shift32_imm_in64(const DecodedInstruction& instr,
                                  u64 next_rip);
    void compile_shift32_cl_in64(const DecodedInstruction& instr,
                                 u64 next_rip);
    void compile_shr16_in64(const DecodedInstruction& instr, u64 next_rip);
    void compile_ror32_imm_in64(const DecodedInstruction& instr,
                                u64 next_rip);
    void compile_rol32_imm_in64(const DecodedInstruction& instr,
                                u64 next_rip);
    void compile_rotate32_cl_in64(const DecodedInstruction& instr,
                                  u64 next_rip);

    /// The rest of compile_64bit's families, one TU each under ops/. nullopt
    /// means "not one of mine", so compile_64bit tries the next; split out
    /// of compile_64bit, see ADR-0006.
    [[nodiscard]] std::optional<bool> compile_mov64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_mov64's larger case arms (ops/mov64.cpp). A bool result of
    /// false is the arm's `return false`; true is its `break`.
    void compile_mov64_r64_rm64(const DecodedInstruction& instr, u64 next_rip);
    void compile_mov64_rm64_r64(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_mov64_byte(const DecodedInstruction& instr,
                                          u64 next_rip);
    void compile_mov64_lea_r32(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_mov64_r32_rm32(const DecodedInstruction& instr,
                                              u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_bit_ops64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_narrow_alu64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_narrow_alu64's case groups (ops/narrow_alu64.cpp). Each emits
    /// its instruction; compile_narrow_alu64 runs the block tail.
    void compile_narrow64_shr8_by1(const DecodedInstruction& instr,
                                   u64 next_rip);
    void compile_narrow64_cmp8(const DecodedInstruction& instr, u64 next_rip);
    void compile_narrow64_xor_r8_rm8(const DecodedInstruction& instr,
                                     u64 next_rip);
    void compile_narrow64_sub_and_or8(const DecodedInstruction& instr,
                                      u64 next_rip);
    void compile_narrow64_test8(const DecodedInstruction& instr, u64 next_rip);
    void compile_narrow64_test16(const DecodedInstruction& instr, u64 next_rip);
    void compile_narrow64_cmp16(const DecodedInstruction& instr, u64 next_rip);
    void compile_narrow64_add_sub16(const DecodedInstruction& instr,
                                    u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_arithmetic64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_arithmetic64's 32-bit ADD/SUB/AND/OR/XOR r/m32 arm and its
    /// lowerings (ops/arithmetic64.cpp).
    void compile_alu32_arith_in64(const DecodedInstruction& instr,
                                  u64 next_rip);
    std::pair<CpuState::FlagOp, NzcvState> emit_alu32_arith_op(
        Opcode opcode, u8 dst, u8 src);
    void emit_alu32_arith_source(const Operand& op1);
    void emit_alu32_arith_mem_rmw_linear64(const DecodedInstruction& instr,
                                           u64 next_rip);
    void emit_rmw_slow_path_flags(CpuState::FlagOp op, const PendingStubStore& skipped);
    void emit_alu32_arith_mem_rmw_wslot(const DecodedInstruction& instr,
                                        u64 next_rip);
    void emit_alu32_arith_pinned_inplace(const DecodedInstruction& instr,
                                         u8 dst_pin);
    [[nodiscard]] std::optional<bool> compile_adc_sbb64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    /// compile_adc_sbb64's case arms and its RFLAGS publisher
    /// (ops/adc_sbb64.cpp).
    void emit_adc_sbb64_rflags(u8 carry_cond, bool hold);
    void emit_publish_adc_sbb64_rflags(bool held);
    void compile_adc64_imm(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc32_in64(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb32_in64(const DecodedInstruction& instr, u64 next_rip);
    void compile_adc64_rm(const DecodedInstruction& instr, u64 next_rip);
    void compile_sbb64_forms(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_compare64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    void compile_unary32_in64(const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_unary64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_stack64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_control64(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip,
        bool is_last);
    /// compile_control64's per-opcode lowerings (ops/control64.cpp); each
    /// returns what its case arm returned.
    bool compile_control64_jmp_rel(const DecodedInstruction& instr,
                                   u64 next_rip);
    bool compile_control64_jcc(const DecodedInstruction& instr,
                               u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_control64_call_rel32(const DecodedInstruction& instr,
                                      u64 instr_rip, u64 next_rip);
    bool compile_control64_ret_near(u64 instr_rip);
    bool compile_control64_ret_near_imm16(const DecodedInstruction& instr,
                                          u64 instr_rip);
    bool compile_control64_jmp_rm64(const DecodedInstruction& instr,
                                    u64 next_rip);
    bool compile_control64_call_rm64(const DecodedInstruction& instr,
                                     u64 instr_rip, u64 next_rip);
    /// Whether @p instr (FF /2 or FF /4) reads its target through a
    /// RIP-relative pointer that holds the runtime CFG dispatch stub right
    /// now (guard_cf_dispatch.hpp). Only decides where the guard is emitted:
    /// the guard re-checks at run time, so a wrong guess costs nothing but
    /// the guard.
    [[nodiscard]] bool cfg_dispatch_site(const DecodedInstruction& instr,
                                         u64 next_rip) const;
    /// With the indirect target already in @p target_reg: when it is
    /// JitContext::guard_cf_dispatch_stub (a `jmp rax`) and guest RAX is
    /// canonical, replace it with RAX. Clobbers X0, X2 and X3; leaves host
    /// NZCV untouched.
    void emit_cfg_dispatch_redirect(u8 target_reg);
    [[nodiscard]] std::optional<bool> compile_flags64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_mul_div64(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip,
        bool is_last);
    [[nodiscard]] std::optional<bool> compile_misc64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_string_ops64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_sse64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);
    [[nodiscard]] std::optional<bool> compile_sse_move64(
        const DecodedInstruction& instr, u64 next_rip, bool is_last);

    /// compile_sse64's larger case arms (ops/sse64.cpp). false when the arm
    /// declines the instruction; true when it reached the old `break`, after
    /// which compile_sse64 runs finish_op64_block.
    [[nodiscard]] bool compile_sse64_paddd(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse64_xor(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse64_palignr(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse64_blendpd(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse64_pmovmskb(const DecodedInstruction& instr);
    [[nodiscard]] bool compile_sse64_pshufb(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse64_pshufd(
        const DecodedInstruction& instr, u64 next_rip);

    /// compile_sse_move64's case arms (ops/sse_move64.cpp). false when the
    /// arm declines the instruction; true when it reached the old `break`,
    /// after which compile_sse_move64 runs finish_op64_block.
    [[nodiscard]] bool compile_sse_move64_movsd_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_movsd_store(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_movd_rm32_xmm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_movlp_movhp_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_load128(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_load256(
        const DecodedInstruction& instr, u64 next_rip, u8 dst_xmm);
    [[nodiscard]] bool compile_sse_move64_store128(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_store256(
        const DecodedInstruction& instr, u64 next_rip, u8 src_xmm);
    [[nodiscard]] bool compile_sse_move64_movq_xmm_rm64(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_move64_movq_rm64_xmm(
        const DecodedInstruction& instr, u64 next_rip);

    /// End-of-block tail for a non-control-flow op in a 64-bit block.
    void finish_op64_block(u64 next_rip, bool is_last);

    /// compile_64bit's phases (ops/ops64.cpp): the VEX.128 SSE bridge, and
    /// the 8/16/32-bit forms routed to the 32-bit compilers.
    bool compile_vex_sse_bridge64(const DecodedInstruction& instr,
                                  u64 instr_rip, u64 next_rip, bool is_last);
    bool compile_route32_in_64bit(const DecodedInstruction& instr,
                                  u64 instr_rip, u64 next_rip, bool is_last);

    /// AVX/AVX2/FMA3/F16C opcodes outside the legacy SSE opcode range.
    /// nullopt when the opcode is not one of them, so `compile_sse` continues
    /// into its own switch. Split out of compile_sse; see ADR-0006.
    [[nodiscard]] std::optional<bool> compile_avx_unique(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip,
        bool is_last);

    /// compile_avx_unique's case arms, one per opcode group (ops/avx.cpp).
    /// false when the arm declines the instruction (emitting nothing past
    /// that point); true when it reached the old `break`, after which
    /// compile_avx_unique runs finish_vector_block.
    [[nodiscard]] bool compile_avx_f16c_cvtph2ps(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_fma3(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_fma3_alternating(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_vzero(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_broadcast_reg(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_broadcast_mem(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_vextract128(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] bool compile_avx_vinsert128(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_vpblendd(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_vperm2x128(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_vpermq_imm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_blendv(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_variable_shift(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_vpermil_imm(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_vpermd(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_vpermil_var(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_vtest(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_avx_maskmov(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_avx_gather(
        const DecodedInstruction& instr);

    /// The legacy SSE opcode space of compile_sse, one family per
    /// ops/sse_*.cpp (ADR-0006 step 3; the arms are the old single
    /// switch's, verbatim). nullopt when the opcode is not in the family,
    /// so compile_sse tries the next one; false when the family declines
    /// it; true when its arm reached `break`. Unlike compile_avx_unique,
    /// true does not mean the block tail was emitted: compile_sse then
    /// runs the shared tail itself (MMX-state entry for an MM operand,
    /// then finish_vector_block), exactly as after the old switch.
    [[nodiscard]] std::optional<bool> compile_sse_data(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_data's case arms (ops/sse_data.cpp): false declines the
    /// instruction, true is the arm's old `break`.
    [[nodiscard]] bool compile_sse_data_load_aligned128(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movntdqa(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_load_unaligned128(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_store128(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movlhps_movhlps(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_sse_data_movlp_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movlp_store(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movhp_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movhp_store(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movd_xmm_rm32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movd_rm32_xmm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movq_xmm_xmmm64(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movq_xmmm64_xmm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_pmovmskb(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_sse_data_movss_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movss_store(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movsd_load(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movsd_store(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_data_movmskps(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_sse_data_movmskpd(
        const DecodedInstruction& instr);
    [[nodiscard]] bool compile_sse_data_maskmovdqu(
        const DecodedInstruction& instr, u64 instr_rip);
    [[nodiscard]] std::optional<bool> compile_sse_conv_packed(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_conv_packed's case arms (ops/sse_conv_packed.cpp): false
    /// declines the instruction, true is the arm's old `break`.
    [[nodiscard]] bool compile_sse_cvtps2pd(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_sse_cvtdq2ps(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_sse_cvtps2dq(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_sse_cvtdq2pd(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_sse_cvtpd2ps(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] bool compile_sse_cvtpd2dq(const DecodedInstruction& instr,
                                            u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_int(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_int's case arms (ops/sse_int.cpp): false declines the
    /// instruction, true is the arm's old `break`.
    [[nodiscard]] bool compile_sse_neon_rr(const DecodedInstruction& instr,
                                           u64 next_rip, u32 neon_enc,
                                           u16 reg_opid, u16 mem_opid);
    [[nodiscard]] bool compile_sse_pmovx(const DecodedInstruction& instr,
                                         u64 next_rip);
    [[nodiscard]] bool compile_sse_pmulh(const DecodedInstruction& instr,
                                         u64 next_rip);
    [[nodiscard]] bool compile_sse_pmaddwd(const DecodedInstruction& instr,
                                           u64 next_rip);
    [[nodiscard]] bool compile_sse_pmaddubsw(const DecodedInstruction& instr,
                                             u64 next_rip);
    [[nodiscard]] bool compile_sse_psadbw(const DecodedInstruction& instr,
                                          u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_fp_packed(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_fp_packed's arms (ops/sse_fp_packed.cpp). Each returns
    /// false when it declines the instruction and true when it lowered it.
    /// Packed ADD/SUB/MUL/DIV PS/PD: finite NEON, Inf/NaN → jit_sse_op.
    [[nodiscard]] bool compile_sse_fp_packed_finite(
        const DecodedInstruction& instr, u64 next_rip, u32 neon_enc_base,
        u32 reg_opid, u32 mem_opid, bool is_pd, bool do_div);
    [[nodiscard]] bool compile_sse_fp_packed_sqrt(
        const DecodedInstruction& instr, u64 next_rip, bool is_pd,
        u32 reg_opid, u32 mem_opid);
    [[nodiscard]] bool compile_sse_fp_packed_addsub(
        const DecodedInstruction& instr, u64 next_rip);
    /// compile_sse_fp_packed_finite's steps and the locals they share
    /// (defined in ops/sse_fp_packed.cpp). A step returning
    /// std::optional<bool> ends the lowering when it has a value.
    struct SseFpPackedFinite;
    [[nodiscard]] std::optional<bool> sse_fp_finite_prepare(
        const DecodedInstruction& instr, SseFpPackedFinite& s);
    [[nodiscard]] std::optional<bool> sse_fp_finite_cache(
        const DecodedInstruction& instr, u64 next_rip, SseFpPackedFinite& s);
    [[nodiscard]] std::optional<bool> sse_fp_finite_load(
        const DecodedInstruction& instr, u64 next_rip, SseFpPackedFinite& s);
    void sse_fp_finite_compute(SseFpPackedFinite& s);
    void sse_fp_finite_div_inexact(SseFpPackedFinite& s);
    [[nodiscard]] bool sse_fp_finite_cold_arm(
        const DecodedInstruction& instr, u64 next_rip, SseFpPackedFinite& s);
    void sse_fp_finite_inline_arm(
        const DecodedInstruction& instr, u64 next_rip, SseFpPackedFinite& s);
    [[nodiscard]] std::optional<bool> compile_sse_neon_stencils(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_neon_stencils' disjoint stencil families
    /// (ops/sse_neon_stencils.cpp); each returns nullopt outside its family.
    [[nodiscard]] std::optional<bool> compile_sse_neon_stencils_regonly(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_neon_stencils_uzp_pair(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_neon_stencils_pack(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_fp_reciprocal(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_fp_scalar(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    /// compile_sse_fp_scalar's steps and the state they share (defined in
    /// ops/sse_fp_scalar.cpp). sse_fp_scalar_gated returns nullopt to fall
    /// through to the helper forms, false to refuse, true when lowered.
    struct SseFpScalar;
    struct SseFpScalarGated;
    [[nodiscard]] bool sse_fp_scalar_classify(
        const DecodedInstruction& instr, SseFpScalar& s);
    [[nodiscard]] std::optional<bool> sse_fp_scalar_gated(
        const DecodedInstruction& instr, u64 next_rip, const SseFpScalar& s);
    void sse_fp_scalar_add_sub_mul(
        const DecodedInstruction& instr, u64 next_rip,
        const SseFpScalarGated& g);
    void sse_fp_scalar_div_load(
        const DecodedInstruction& instr, u64 next_rip,
        const SseFpScalarGated& g);
    void sse_fp_scalar_div(
        const DecodedInstruction& instr, u64 next_rip,
        const SseFpScalarGated& g);
    void sse_fp_scalar_div_special_arm(const SseFpScalarGated& g);
    void sse_fp_scalar_fallback(
        const DecodedInstruction& instr, u64 next_rip, const SseFpScalar& s);
    [[nodiscard]] std::optional<bool> compile_sse_crypto(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_shuffle(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_pshufb(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_pshuf_imm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_unpack(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_palignr(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_blend_imm(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool sse_shuffle_blendv(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_shift(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_insert_extract(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_round(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_cmp(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    // compile_sse_cmp's case arms (ops/sse_cmp.cpp); each returns false
    // where the arm refused and true where it reached `break`.
    [[nodiscard]] bool compile_sse_cmp_packed(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_cmp_scalar(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_comis(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_mmx_forms(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    // compile_sse_mmx_forms's CVT(T)PS2PI / CVT(T)PD2PI arms
    // (ops/sse_mmx_forms.cpp); false where the arm refused, true at `break`.
    [[nodiscard]] bool compile_sse_mmx_cvtps2pi(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_mmx_cvtpd2pi(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_state(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse4_helper_ops(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    [[nodiscard]] std::optional<bool> compile_sse_conv_scalar(
        const DecodedInstruction& instr, u64 instr_rip, u64 next_rip);
    // compile_sse_conv_scalar's case arms (ops/sse_conv_scalar.cpp); each
    // returns false where the arm refused and true where it reached `break`.
    [[nodiscard]] bool compile_sse_conv_cvtsi2ss_rm32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_conv_cvtsi2sd_rm32(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_conv_fp2si(
        const DecodedInstruction& instr, u64 next_rip, bool dbl, bool wide,
        bool truncate);
    [[nodiscard]] std::optional<u8> emit_sse_scalar_source(
        const DecodedInstruction& instr, const Operand& op, bool dbl,
        u64 next_rip);
    [[nodiscard]] u8 emit_sse_scalar_dest(u8 dst);
    [[nodiscard]] bool emit_sse_scalar_merge(u8 dst, u8 v, bool dbl);
    /// DPPS/DPPD in host FP (ops/sse4_helper_ops.cpp).
    [[nodiscard]] bool emit_sse_dot_product(const DecodedInstruction& instr, u8 imm,
                                            bool dbl, u64 next_rip);
    [[nodiscard]] bool compile_sse_conv_cvtss2sd(
        const DecodedInstruction& instr, u64 next_rip);
    [[nodiscard]] bool compile_sse_conv_cvtsd2ss(
        const DecodedInstruction& instr, u64 next_rip);

    /// The end-of-block tail a vector lowering reaches by `break`.
    void finish_vector_block(u64 next_rip, bool is_last);

    /// SSE register-to-register copy with a helper fallback. Promoted out of
    /// compile_sse, where it was a lambda its own case arms closed over.
    /// V<dst> = the CMPPS/CMPPD predicate `pred` (imm8[4:0]; imm8[4] swaps
    /// quiet/signalling, which changes MXCSR.IE, not the mask) of
    /// V<a> = SRC1 against V<b> = SRC2, per element of size `dbl`, raising
    /// invalid operation in the host FPSR exactly as Intel SDM Vol. 2 CMPPS
    /// Table 3-1 has it. `scalar` (CMPSS/CMPSD): element 0 only, in the
    /// compare and in the exception; the rest of V<dst> is unspecified.
    /// Clobbers V2, V3.
    void emit_fp_cmp_predicate(u8 dst, u8 pred, bool dbl, u8 a = 0,
                               u8 b = 1, bool scalar = false);
    /// SHA1RNDS4/SHA1NEXTE/SHA1MSG1/SHA1MSG2 on FEAT_SHA1: XMM @p dst :=
    /// OP(XMM @p dst, V1). The caller has put the second operand in V1.
    void emit_sha1_native(Opcode op, u8 dst, u8 imm8);
    /// Give V<r>, the fused result of a*b+c (any sign variant), x86 NaN
    /// semantics: an invalid result with no NaN input is the negative QNaN
    /// indefinite, and a NaN input propagates quieted with its sign intact,
    /// priority a, then b, then c (tools/oracle_probe/fma_nan_priority_probe).
    /// ARM FMLA/FMADD prefer the addend and SNaNs, and FNEG flips a NaN's
    /// sign. a/b/c/r must be distinct from the three temps. Clobbers X0.
    void emit_x86_fma_nan_fixup(u8 r, u8 a, u8 b, u8 c, bool dbl,
                                u8 t0, u8 t1, u8 t2);
    void emit_sse_reg_copy(u8 dst_xmm, u8 src_xmm, u16 fallback_op_id);
    /// 128-bit guest load into an XMM slot, fast path plus helper fallback.
    void emit_sse_load_mem128_fast(u8 dst_xmm, u8 guest_addr_reg, u32 mem_op_id,
                                   bool aligned16 = false);
    /// 128-bit guest store from an XMM slot, fast path plus helper fallback.
    /// @p instr_rip is published before the helper so a fault names the store.
    void emit_sse_store_mem128_fast(u8 src_xmm, u8 guest_addr_reg,
                                    u64 instr_rip);
    /// A 16- or 32-byte vector store of the CpuState bytes at @p lo_off
    /// (and @p hi_off for bytes 16-31) to the guest EA in @p addr_reg, as one
    /// validated write: a store denied anywhere performs none of itself and
    /// raises the access violation Windows reports (Intel SDM Vol. 3A 6.15;
    /// tools/oracle_probe/simd_store_fault_probe.expected). A 32-bit block
    /// with the linear model stores inline when the operand stays in one
    /// guest page that holds no code; everything else calls
    /// jit_mem_write_span. Clobbers X0-X17 and the vector scratch; the
    /// caller holds NZCV when it is live.
    void emit_vec_store_span(u8 addr_reg, u32 lo_off, u32 hi_off, u32 width,
                             u64 instr_rip);
    /// The jit_mem_write_span call of emit_vec_store_span, with no fast path.
    void emit_vec_store_span_helper(u8 addr_reg, u32 lo_off, u32 hi_off,
                                    u32 width, u64 instr_rip);

    /// Link into `target`, or fall back to the dispatcher tail.
    ///
    /// Every constant-successor terminator in the JIT ends this way, and the
    /// fallback -- spill the loop counter, then a Continue epilogue -- was
    /// open-coded at TWENTY call sites across `control.cpp`, `ops64.cpp`,
    /// `arithmetic.cpp`, `mov.cpp` and `jit_compiler.cpp`, identically. That
    /// is the duplication class that let the two-store lazy-flag publication
    /// land on the 32-bit path and silently miss x64: a fix applied to one
    /// copy of an idiom is not applied to the others, and nothing says so.
    ///
    /// Behaviour is byte-identical to the open-coded form; `ji_off` at every
    /// site was `jit_iters_offset()` (verified: all 66 definitions).
    void emit_tail_link_or_exit(u64 target,
                                LinkEdge edge = LinkEdge::None);

    /// Opt-in x64 direct-CALL entry. After the architectural guest stack push
    /// has retired, validate depth, exact target, pin layout, and call entry,
    /// then BLR through the target's native landing pad. Every miss uses the
    /// established linked/dispatcher CALL tail. The post-BLR continuation is
    /// present for the matching native RET slice; until then it is unreachable.
    bool emit_linked_call_continue(u64 target, u64 next_rip);

    /// Native guest CALL r/m (x64): after the architectural push has retired
    /// and the target is in `target_reg`, BL to a per-site stub that pushes
    /// the same guarded continuation frame a landing pad pushes (guest return
    /// RIP `next_rip`, this JitContext) and then takes the ordinary indirect
    /// / API-call tail to the target. The continuation right after the BL is
    /// where the callee's matching native RET returns, so the host return
    /// stack predicts it. False when it does not apply (nothing emitted).
    bool emit_native_indirect_call(u8 target_reg, u64 next_rip);

    /// The API-crossing resume path's native return: after an in-chain API
    /// call resumes at CpuState.rip, return through the top continuation
    /// frame when it is this chain's frame for exactly that RIP, else BR X16
    /// (the successor's link entry). Emits the BR in both cases.
    void emit_native_ret_or_br16_from_state();
    // ---- VITREO_JIT_CALL_CONT_INLINE --------------------------------------
    // A block ending in a native CALL rel32 goes on compiling the guest code
    // after the CALL as "continuation segments", laid out from the word right
    // after the BL: the callee's RET X4 (predicted by the host return stack
    // from that BL) lands straight in the continuation, with no RIP
    // publication and no linked tail. Each segment is compiled exactly as a
    // block starting at its first instruction and entered through its linked
    // entry (fresh flag / vector / stack-proof state, its own liveness, its
    // own tiers), so a segment is a block that happens to live inside its
    // caller's code. A Jcc whose target is a later segment's start -- an if
    // around the CALL -- branches there (trace_landing).
    //
    // The segment's guest bytes are not part of the block (the decoder is
    // unchanged), so a write to them cannot invalidate the block. Instead the
    // segment is filed in the direct-link unlink registry under its byte
    // range, like a linked edge to it: such a write -- or a link-generation
    // bump -- rewrites the segment's first word into a B to an out-of-line
    // copy of the ordinary continuation (RIP publication + linked tail),
    // which is exactly the code the native return used to run.
    //
    // Anything not handled falls back to that ordinary continuation:
    // no segment is planned, or the CALL does not go native, or (detected
    // after emission) the segment would bake a decoded-instruction pointer
    // or something was emitted after the BL -- the latter two recompile the
    // block with only the segments ahead of that one (m_retry_no_cont).
    // Cold code gets no segments.
    //
    // VITREO_JIT_CALLEE_INLINE: a CALL rel32 of a small function takes the
    // function in as the next segment, and the segment after its RET is what
    // follows the CALL. The guest CALL and RET still push and pop: only the
    // transfers are gone. The RET compares the address it popped with the one
    // the CALL pushed and takes the ordinary RET tail when they differ. A
    // write to the function's bytes fails its segment closed like any other;
    // the stub behind its first word is then the ordinary call.
    //
    // VITREO_JIT_JUMP_INLINE: a JMP rel to code that has run is followed too:
    // its target is the next segment, a copy of the block there.
    static constexpr u32 kMaxContSegments = 8;
    static constexpr u32 kMaxContReturns = 3;      ///< PartEntry::Return ones
    static constexpr u32 kMaxContJumps = 3;        ///< PartEntry::Jump ones
    static constexpr u32 kMaxContSegmentInsns = 64;
    static constexpr u32 kMaxContTotalInsns = 160;
    static constexpr u32 kMaxCalleeInsns = 40;     ///< with what it calls
    static constexpr u32 kMaxCalleeDepth = 3;
    /// Continuation segments planned for the block being compiled, in order.
    std::vector<BasicBlock> m_cont_segs;
    /// How control reaches each of them from the end of the one ahead.
    enum class PartEntry : u8 {
        Return,        ///< a native CALL's callee returns to the word after it
        Callee,        ///< falls in from the CALL rel32 of this function
        InlineReturn,  ///< falls in from the RET of an inlined function
        Jump,          ///< falls in from the JMP rel to it
    };
    std::vector<PartEntry> m_cont_entries;
    /// Next segment of m_cont_segs to emit.
    u32 m_cont_seg_next{0};
    /// The segment being emitted may end in a CALL whose continuation is the
    /// next planned segment.
    bool m_cont_want{false};
    /// emit_linked_call_continue left a BL whose continuation must start at
    /// exactly m_cont_bl_end.
    bool m_cont_pending{false};
    usize m_cont_bl_end{0};
    /// Emitting a continuation segment (not the block's own instructions).
    bool m_in_cont_segment{false};
    /// Compile with at most this many segments (the first one that was
    /// refused after emission, on the retry).
    u32 m_cont_limit{kMaxContSegments};
    u32 m_cont_retry_limit{0};
    bool m_retry_no_cont{false};

    // ---- mixed-tier traces (jit_mixed_tier.cpp) ----------------------------
    //
    // Tier 1 lowers straight-line IR and used to take a block whole or not at
    // all: one instruction without a lowering, or one `if` that skips forward
    // inside the trace, sent every other instruction back to the stencils.
    // Such a trace is cut into segments instead, at the instructions the IR
    // has no lowering for and at every in-trace branch target, and each
    // segment is lowered by the tier that can: all of them in one translation,
    // one after the other. At a segment boundary every guest register, XMM and
    // flag record is in its architectural place, so the
    // boundary is a join any in-trace branch may land on.
    static constexpr u32 kMaxMixedSegments = 24;
    struct MixedSegment {
        u32 first{0};              ///< index of its first instruction
        bool tier1{false};
        BasicBlock view;           ///< its instructions as a block of their own
        ir::IrBlock ir;            ///< tier1: the built segment ...
        IrSnapshotPlan plan;       ///< ... and its allocation
        bool flags_dead{false};    ///< the flags are redefined before any read,
                                   ///< fault or exit from its first instruction
    };
    /// A tier-1 CondExit's taken edge, emitted behind the body.
    struct IrSideExit {
        usize branch_pos{0};
        u64 target{0};
        int arm{-1};               ///< B.cond condition; < 0: CBNZ W0
        bool has_record{false};    ///< flag record the edge publishes
        CpuState::FlagOp op{CpuState::FlagOp::None};
        u8 src{0};
        u8 dst{0};
        bool wide{false};
        bool src_imm{false};       ///< the record's source is `imm`
        u64 imm{0};
        bool has_recipe{false};    ///< ... or makes with `recipe`
        ir::FlagRecoveryPlan recipe{};
        u16 xmm_dirty{0};          ///< homes the edge stores to CpuState
        u64 part_start{0};         ///< start of the trace part it leaves
        u32 part{0};               ///< 0: the block; k: continuation k - 1
    };
    /// Where an in-trace edge may land: a segment boundary of a mixed-tier
    /// part, or the start of a continuation segment. Both are entered with
    /// every guest register and flag in its architectural place. Only a part's
    /// start can be entered from another part: a continuation that a write
    /// made stale is failed closed at its first word.
    struct TraceLanding {
        u64 start{0};
        u32 code_pos{0};
        u32 part{0};
        bool part_start{false};
        bool flags_dead{false};    ///< see MixedSegment::flags_dead
    };
    /// The tiers of continuation segment k: whole (tier 1, or else stencils)
    /// or cut into segments like a mixed-tier block. Empty: stencils.
    std::vector<std::vector<MixedSegment>> m_cont_tiers;
    void cont_plan_tiers();
    std::vector<TraceLanding> m_trace_landings;
    u32 m_trace_part{0};
    std::vector<MixedSegment> m_mixed_segs;
    /// Tier-1 side exits of a trace that goes on past the segment they are in
    /// (mixed-tier, or with continuation segments): emitted behind the last
    /// one, once every place they may branch to has a position.
    std::vector<IrSideExit> m_trace_exits;
    bool m_mixed_active{false};
    /// The segment being emitted falls through into the next one.
    bool m_mixed_open_end{false};
    /// A stencil of the current segment could not be emitted.
    bool m_mixed_failed{false};
    /// The segment being emitted, and the trace's own decoded array for its
    /// instructions (delegate stencils bake pointers into it, and only the
    /// trace's array outlives the compile).
    u32 m_mixed_index{0};
    const DecodedInstruction* m_mixed_insns{nullptr};
    bool m_force_no_mixed{false};
    bool m_retry_no_mixed{false};
    /// Every path from instruction @p i of @p block redefines all flags before
    /// anything reads them, faults or leaves the block.
    [[nodiscard]] static bool flags_dead_from(const BasicBlock& block, u32 i) noexcept;
    [[nodiscard]] bool mixed_plan_block(const BasicBlock& block);
    [[nodiscard]] u32 mixed_try_tier1(const BasicBlock& block, u32 first,
                                      u32 count, u64 rip, MixedSegment& seg);
    void mixed_mark_dead_live_out() noexcept;
    void mixed_begin_segment(MixedSegment& seg, bool fp_installed);
    /// Where the taken edge at @p branch_pos to @p target may join the trace,
    /// or null.
    [[nodiscard]] const TraceLanding* trace_landing(u64 target, usize branch_pos,
                                                    u32 part, u64 part_start) const noexcept;
    void trace_flush_side_exits();
    void ir_snap_emit_side_exit(const IrSideExit& e);
    void ir_snap_publish_side_exit_record(const IrSideExit& e);
    void reset_segment_flow_state();
    /// Direct-link unlink sequence observed before the segments were decoded.
    u64 m_cont_unlink_seq{0};
    /// Link generation observed at the same moment (a bump fails them all).
    u32 m_cont_link_gen{0};
    /// A native CALL whose fallback (unpatched BL, stale guard, hop budget)
    /// is emitted out of line because its continuation follows the BL.
    struct ContCallFallback {
        std::vector<usize> cbnz;
        usize hop_cap{static_cast<usize>(-1)};
        usize bl{0};
        u64 target{0};
        u64 seg_start{0};
    };
    std::vector<ContCallFallback> m_cont_fallbacks;
    /// One inline continuation: its first word, the out-of-line ordinary
    /// continuation the first word is rewritten to branch to, and the guest
    /// bytes it was compiled from.
    struct InlineCont {
        usize first_word{0};
        usize stub{static_cast<usize>(-1)};
        u64 lo{0};
        u64 hi{0};
        u64 call_seg_start{0};
        /// The ordinary continuation's link class: JmpRel after a CALL r/m
        /// inline-cache BLR, else CallRel.
        LinkEdge edge{LinkEdge::CallRel};
        /// The hop-budget test of the backward CALL or JMP to this segment.
        usize hop_cap{static_cast<usize>(-1)};
    };
    std::vector<InlineCont> m_inline_conts;
    LinkEdge m_cont_pending_edge{LinkEdge::CallRel};    ///< InlineCont::edge
    usize m_cont_pending_hop_cap{static_cast<usize>(-1)};
    /// RETs of inlined functions: the branch of the return-address check, and
    /// the ordinary RET tail it takes, emitted out of line.
    struct InlineRetMiss {
        usize branch{0};
        u8 target_reg{0};
        u64 ic_site{0};
        u64 seg_start{0};
        u32 ret_release{0};  ///< m_ret_release of the RET
    };
    std::vector<InlineRetMiss> m_inline_ret_misses;
    /// The miss paths of a CALL r/m inline-cache tail whose hop BLR is
    /// followed by an inline continuation (emit_linked_tail_reg_ic): emitted
    /// out of line with the CALL fallbacks.
    struct IndIcRest {
        u8 t{0};
        bool api_call_tail{false};
        bool two_way{false};
        bool tb{false};
        usize ic0_miss{0};
        usize ic0_null{0};
        usize hop_pos{0};
        usize cap_pos{0};
        u64 seg_start{0};
        /// VITREO_JIT_IND_IC_ADAPT: the first probe word (patched to B .dem)
        /// and the set's counter offset from X5; adapt false = no demotion.
        usize head_pos{0};
        u32 set_idx{0};
        bool adapt{false};
        bool shadow_blr{false};
        /// The pre-hop hit counter (profile) or hop_pos.
        usize hit_pos{0};
        /// VITREO_JIT_IND_IC_PROFILE slot address, 0 when off.
        u64 prof{0};
    };
    std::vector<IndIcRest> m_cont_ic_rests;
    /// VITREO_JIT_IND_IC_COLD: inline-cache rests of this block compile,
    /// emitted after m_hot_end_pos by compile_flush_block_tails.
    std::vector<IndIcRest> m_cold_ic_rests;
    /// Rests may be deferred (set per block compile, cleared by the flush).
    bool m_ic_rest_cold_ok{false};
    void emit_flush_cold_ic_rests();
    void emit_ind_ic_rest(const IndIcRest& r);
    /// The continuation of the CALL whose return RIP is @p next_rip may be
    /// the next planned segment (inline after its BL / BLR).
    [[nodiscard]] bool cont_inline_next(u64 next_rip) const noexcept {
        return part_next(PartEntry::Return, next_rip);
    }
    [[nodiscard]] bool part_next(PartEntry entry, u64 start) const noexcept {
        return m_cont_want && m_cfg.call_cont_inline_enabled &&
               m_cfg.shadow_rspidx_enabled &&
               m_cont_seg_next < m_cont_segs.size() &&
               m_cont_entries[m_cont_seg_next] == entry &&
               m_cont_segs[m_cont_seg_next].start_addr == start;
    }
    /// The function a retired CALL rel32 goes to is the next part.
    bool emit_inlined_call(u64 target);
    /// Nothing for the JMP rel to @p target when that is the next part.
    bool emit_inlined_jump(u64 target);
    /// The fall into the next part from a constant branch to @p target.
    void emit_part_entry(u64 target, LinkEdge edge);
    /// The RET that leaves its RIP in @p target_reg ends an inlined function.
    bool emit_inlined_ret(u8 target_reg, u64 ic_site);
    /// The guest pages the planned segments were decoded from, marked as
    /// holding translated code for the length of the compile.
    struct ContPlanPages {
        GuestMemory& memory;
        std::vector<GuestAddr> pages;
        void hold(GuestAddr lo, GuestAddr hi);
        ~ContPlanPages();
    };
    /// Plan the segments that follow @p block (empty when the feature is off
    /// or the block does not end in a CALL or JMP rel).
    void cont_plan_segments(const BasicBlock& block, ContPlanPages& pages);
    struct ContPlan {
        const BasicBlock& block;
        ContPlanPages& pages;
        u32 total;
        u32 returns{0};
        u32 jumps{0};
    };
    /// Plan the part at @p start. False when it does not fit or cannot be read.
    bool cont_plan_part(ContPlan& plan, u64 start, PartEntry entry);
    /// Plan what follows the last part. True when an inlined function (depth
    /// > 0) ends in its RET.
    bool cont_plan_rest(ContPlan& plan, u32 depth, u32 insn_limit);
    [[nodiscard]] bool branch_target_inlinable(u64 target) const;
    /// Decode one segment at @p start: up to the first block-ending
    /// instruction (any branch, CALL, RET, POPF/IRET/INT/SYSCALL...).
    bool cont_decode_segment(u64 start, BasicBlock& out);
    [[nodiscard]] bool cont_call_opcode(Opcode op) const noexcept;
    /// Whether @p seg's code may begin with a word that linking rewrites: a
    /// direct link's guard, or the branch of a mid-block Jcc.
    [[nodiscard]] static bool part_may_begin_with_link(const BasicBlock& seg) noexcept;
    /// Reset the per-block flow state for a segment starting at seg.
    void cont_begin_segment(const BasicBlock& seg, bool stencils);
    /// Out-of-line CALL fallbacks and ordinary continuations (hot tail).
    void emit_flush_cont_stubs();
    /// File every inline continuation of the block just placed at @p mem.
    void cont_register_sites(u8* mem, bool split, u32 split_bytes,
                             u32 cold_delta_bytes, u64 chunk_generation);
public:
    /// Tests: inline continuations ever filed, and those still intact
    /// (first word not yet rewritten to the ordinary continuation).
    [[nodiscard]] static u64 inline_cont_registered_for_test() noexcept;
    /// Plan continuations for a block's first, counting compile too.
    static void set_inline_cont_in_cold_code_for_test(bool on) noexcept;
    [[nodiscard]] static usize inline_cont_live_for_test() noexcept;
    /// Tests: what an executable write to [addr, addr + size) does to links.
    static usize unlink_written_for_test(GuestAddr addr, usize size) noexcept {
        return unlink_direct_links_overlapping(addr, size, true);
    }
private:

    /// True when `target` is this block's start or an already-compiled insn.
    /// `arm_pos` is the code-buffer index to B to (quantum-capped loop).
    [[nodiscard]] bool find_in_block_loop_pos(u64 target, u32& arm_pos) const;

    /// Same L1 tail-link as emit_linked_tail_continue, but the guest RIP is
    /// already in `target_reg` (RET / JMP r/m / CALL r/m). Caller must have
    /// stored that RIP into CpuState. Returns true if the tail was emitted.
    /// When `try_rsb_first` is true, attempt a software RSB pop before L1
    /// (RET paths); shared hop-cap / NZCV fill / BR tail.
    /// `api_call_tail` marks an indirect CALL/JMP: its L1 miss takes the
    /// in-chain API thunk exit (emit_shared_api_call_exit) instead of the
    /// plain continue exit when inchain_thunks_codegen() is on.
    bool emit_linked_tail_reg(u8 target_reg,
                             bool try_rsb_first = false,
                             bool native_ret = false,
                             bool api_call_tail = false,
                             u64 ic_site = 0);
    /// VITREO_JIT_RET_IC form of the tail at guest @p site_rip: probe this
    /// thread's inline-cache set for the site (JitContext::ind_ic), then L1
    /// way 0 and way 1 inline, refilling the set on an L1 hit.
    void emit_linked_tail_reg_ic(u8 target_reg, bool api_call_tail,
                                 u64 site_rip);
    /// VITREO_JIT_SHADOW_CALL_IND: the guest return RIP of the CALL r/m whose
    /// tail is being emitted, or 0. Set by the CALL lowering around its
    /// emit_linked_tail_reg call; the inline-cache tail then ends in
    /// emit_shadow_call_blr instead of BR X16.
    u64 m_shadow_call_ret_rip{0};
    /// The inline-cache tail being emitted belongs to a tier-1 IR block
    /// (VITREO_JIT_IND_IC_PROFILE labels its sites).
    bool m_ic_emit_ir{false};
    /// VITREO_JIT_IND_IC_ADAPT: patch the site execute() found in
    /// JitContext::ic_demote_* (see emit_ind_ic_rest).
    void service_ic_demote() noexcept;
    /// Clear the inline-cache sets filled since the last clear (all of
    /// them once the fill list overflowed); invalidate_return_predictors.
    void wipe_ind_ic() noexcept;
    /// Zero the inline-cache entries tagged @p tag in the sets filled since
    /// the last wipe (ic_fill_bits); no other set can hold an entry.
    void purge_ind_ic_tag(u64 tag) noexcept;
    [[nodiscard]] static bool ind_ic_adapt_enabled() noexcept;
    [[nodiscard]] static u32 ind_ic_adapt_bit() noexcept;
    [[nodiscard]] bool shadow_call_ind_enabled() const noexcept;
    /// VITREO_JIT_SHADOW_PAD_STACK_RIP for this block's pin layout: the pad
    /// loads the return RIP from guest [RSP]; the CALL skips the X21 MOVs.
    /// A pure function of config + pin layout, so a caller and the callee it
    /// links to (same layout) always agree.
    [[nodiscard]] bool shadow_pad_stack_rip() const noexcept;
    /// VITREO_JIT_SHADOW_RSPIDX applies to this block: config on and its pin
    /// layout pins RSP and the linear base (both sides of a link share it).
    [[nodiscard]] bool shadow_rspidx_active() const noexcept;
    /// RSPIDX push for the CALL whose BL/BLR is the word right after this
    /// sequence: entry ((RSP >> 3) & mask) = {guest [RSP], BL + 4}.
    /// Uses X3, X4, X17.
    /// @p words_to_bl: words between the end of the push and the BL
    /// (VITREO_JIT_CALL_HEAD_PATCH puts the 4-word link guard there).
    /// 32-bit code writes the CALL's return address @p ret_rip as a constant.
    void emit_shadow_tab_push(u64 ret_rip, u32 words_to_bl = 0);
    /// X@p dst = the return RIP a CALL has just stored at guest [RSP].
    void emit_load_pushed_return_rip(u8 dst);
    /// The register that still holds the return RIP the CALL has just stored,
    /// or 0xFF.
    [[nodiscard]] u8 pushed_return_rip_reg() const noexcept;
    /// VITREO_JIT_CALL_HEAD_PATCH (latched).
    [[nodiscard]] static bool call_head_patch_on() noexcept;
    /// Push {ret_rip, continuation} on the shadow-ret ring, BLR X16 (the
    /// callee's linked entry), then emit the continuation: a linked tail to
    /// ret_rip entered by the callee's native RET with its flag state.
    void emit_shadow_call_blr(u64 ret_rip);
    /// VITREO_JIT_CONT_WAY1_INLINE (under VITREO_JIT_RET_IC): constant-target
    /// stubs keep their L1 way-1 probe inline instead of in a cold arm.
    [[nodiscard]] static bool cont_way1_inline() noexcept;
    /// emit_linked_tail_reg's branch sites still to be patched: the sticky
    /// ring / RSB prefix's, then the L1 probe's.
    struct LinkedTailRsbSites {
        usize sticky0_b_hop = 0;
        usize sticky1_b_hop = 0;
        usize rsb_b_l1_empty = 0;
        usize rsb_b_l1_null = 0;
        usize rsb_bne_l1 = 0;
        usize rsb_b_hop = 0;
    };
    struct LinkedTailL1Sites {
        usize cbz_l1_pos = 0;
        usize w0_miss = 0;
        usize hit_pos = 0;
        usize cbz_cc_pos = 0;
        usize bhs_pos = 0;
        usize hit_end = 0;
        bool hop_cap_tbnz = false;  ///< bhs_pos is TBNZ W22, #12 (hop_cap_tbnz())
    };
    /// Image emission: a hop budget tests W22 bit 12 with one TBNZ instead of
    /// UBFX W4 + CBNZ W4. TBNZ reaches +-32 KiB, and an image places a
    /// block's hot and cold parts in one 32 KiB window; a block whose
    /// emission outgrows the reach is declined (cold_branch_disp) and runs
    /// arena code, whose budget keeps the imm19 CBNZ.
    [[nodiscard]] bool hop_cap_tbnz() const noexcept;
    /// Whether L1 probes omit their null-table test: JitContext::
    /// block_cache_l1 is never null (BlockCache::empty_l1 without a cache).
    /// VITREO_JIT_L1_ALWAYS_PRESENT=0 keeps the test.
    [[nodiscard]] static bool l1_always_present() noexcept;
    /// ADD W22, W22, #1, then UBFX W4 unless @p tbnz; returns the branch
    /// placeholder for hop_cap_branch().
    usize emit_hop_cap_test(bool tbnz);
    void emit_shared_entry_probe();
    void emit_shared_entry_branch();
    /// The hop budget's branch at @p pos to @p dest (word indices).
    u32 hop_cap_branch(bool tbnz, usize pos, usize dest);
    void emit_linked_tail_reg_rsb_prefix(u8 target_reg,
                                         LinkedTailRsbSites& rsb);
    void emit_linked_tail_reg_l1_hit(u8 target_reg, bool try_rsb_first,
                                     bool rsb_emitted,
                                     const LinkedTailRsbSites& rsb,
                                     LinkedTailL1Sites& l1);
    void emit_linked_tail_reg_miss(u8 target_reg, bool try_rsb_first,
                                   bool api_call_tail,
                                   const LinkedTailL1Sites& l1);

    /// RET linked tail: RSB pop then L1 (see emit_linked_tail_reg).
    bool emit_linked_tail_ret(u8 target_reg);

    /// Emit ARM that pushes `{return_rip, host_link}` onto the software RSB.
    /// `host_link` comes from an inline L1 lookup of `return_rip` (nullptr on
    /// miss / not compiled). Clobbers X16/X17/W3/W4; must not run while
    /// REG_CALL_TMP holds a live callee.
    void emit_rsb_push(u64 return_rip);

    /// Try to inline a CALL rel32 to a recognized MS CRT 64-bit shift
    /// helper (`__allshl` or `__aullshr`). Returns true if the call was
    /// replaced by inline ARM64 (caller must not emit any further
    /// CALL/epilogue logic for this instruction).
    bool try_emit_crt_shift_inline(u64 target, u64 next_rip, bool is_last);

