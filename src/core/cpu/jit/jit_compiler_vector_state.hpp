// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_vector_state.hpp
/// @brief Vector emission state: XMM register cache, V0/D0 forwarding, VEX.256 lane split, compiled-block storage.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_vector_state.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

    // Write-through forwarding for V0 across one adjacent, whitelisted
    // register-register SSE lowering. Most producers are PE32-only; repeated
    // legacy x64 ADDPS also publishes because it is a measured dependent hot
    // shape. The producer still stores its result to CpuState; this only
    // records that V0 holds the same architectural value so the next lowering
    // can omit one reload. compile_instruction() advances and invalidates the
    // pair at every x86 instruction boundary.
    u8 m_xmm_v0_forward_in{0xFF};
    u8 m_xmm_v0_forward_out{0xFF};

    // ---- XMM register cache (block-local, write-through) ----------------
    // Bit n set: V(kXmmCacheBase + n) holds XMMn's architectural low 128 bits.
    // CpuState is always current -- every lowering that writes an XMM still
    // stores it -- so the cache is only a copy, and clearing it is always
    // correct. It is cleared at block entry, at every in-block join, after an
    // instruction whose hot path called a C++ helper (V16-V31 are AAPCS64
    // caller-saved), and after any instruction that touches vector state
    // without maintaining it (xmm_cache_note_instruction). A cold path that
    // calls a helper and rejoins reloads the entries that were live at its
    // site. XMM15 is not cached: V31 is the lazy-flag scratch (kFlagPairVec).
    // VITREO_JIT_XMM_CACHE=0 disables it.
    static constexpr u8 kXmmCacheBase = 16;
    static constexpr u8 kXmmCacheCount = 15;
    u16 m_xmm_cache{0};
    bool m_vregs_clobbered{false};
    bool m_xmm_cache_aware{false};
    [[nodiscard]] bool xmm_cache_on() const noexcept;
    /// The V register holding @p xmm, loading it into its cache register
    /// first when it is not cached. Only when xmm_cache_on() and
    /// xmm < kXmmCacheCount.
    u8 xmm_cache_source(u8 xmm);
    /// V(kXmmCacheBase + xmm) now holds @p xmm's value (already stored to
    /// CpuState by the caller).
    /// Does NOT mark the instruction cache-aware: a helper used inside a
    /// larger lowering may be followed by CpuState-only writes, so only a
    /// complete cache-aware lowering sets m_xmm_cache_aware itself.
    void xmm_cache_publish(u8 xmm) noexcept {
        m_xmm_cache = static_cast<u16>(m_xmm_cache | (1u << xmm));
    }
    void emit_xmm_cache_reload(u16 mask);
    void emit_probe_poison_vregs();
    /// After one instruction: apply the invalidation rule above.
    void xmm_cache_note_instruction(const DecodedInstruction& instr) noexcept;
    void xmm_cache_drop_written(const DecodedInstruction& instr) noexcept;
public:
    /// The XMMs (bit n = XMMn) an instruction may write when its lowering is
    /// not cache-aware; 0xFFFF when that cannot be read off its operands.
    [[nodiscard]] static u16 xmm_cache_written_mask(
        const DecodedInstruction& instr) noexcept;
private:
    /// Rewrite a three-register NEON word that reads V0/V1 and writes V0
    /// (every EMIT_SSE_NEON_RR / _FINITE_FP instantiation) to read @p v0 /
    /// @p v1 in their places and write @p d.
    [[nodiscard]] static u32 xmm_rebind_v01(u32 enc, u8 d, u8 v0, u8 v1) noexcept;
    /// Cache-aware register form of an EMIT_SSE_NEON_RR-shaped lowering:
    /// XMM @p d := enc(XMM @p s1, XMM @p s2), written through to CpuState.
    /// False (nothing emitted) when the cache is off or a register is
    /// outside it; the caller then runs its own lowering.
    [[nodiscard]] bool xmm_cache_rr(u32 enc, u8 d, u8 s1, u8 s2);
    /// Memory form: the r/m operand has already been loaded into V1.
    /// XMM @p d := enc(XMM @p s1, V1). Requires xmm_cache_fits(d, s1).
    void xmm_cache_rm(u32 enc, u8 d, u8 s1);
    /// XMM @p d := XMM @p s, two words either way: a cached source is copied
    /// register to register, an uncached one is loaded straight into d's
    /// cache register. False (nothing emitted) when the cache cannot take it.
    [[nodiscard]] bool emit_xmm_cache_copy(u8 d, u8 s);
    /// MOVSS/MOVSD register form: XMM @p d lane 0 (32 bits, or 64 with
    /// @p qword) := XMM @p s lane 0, the rest of @p d unchanged.
    ///
    /// This and every other partial XMM write stores the WHOLE register. A
    /// store of the lane alone is a word shorter, but the next whole-register
    /// load of the slot then cannot be forwarded from the store buffer and
    /// waits for the store to retire (~4 ns on Apple cores, measured).
    /// False (nothing emitted) when the cache cannot take it.
    [[nodiscard]] bool emit_xmm_cache_copy_lane0(u8 d, u8 s, bool qword);
    /// XMM @p d lane @p lane := GPR @p gpr, the rest unchanged.
    [[nodiscard]] bool emit_xmm_cache_insert_gpr(u8 d, u8 lane, u8 gpr, bool qword);
    /// XMM @p d := zero-extended X@p gpr.
    [[nodiscard]] bool emit_xmm_cache_zext_gpr64(u8 d, u8 gpr);
    /// After a lowering that is not cache-aware, whose words start at
    /// @p start and which found @p cached_in cached: its V-register loads of cached XMM slots become register
    /// moves, and a closing STR Q of its destination leaves that cached.
    void xmm_cache_adopt_instruction(const DecodedInstruction& instr, usize start,
                                     u16 cached_in);
    /// Cache-aware whole-register binary op, both operand shapes:
    /// XMM @p d := enc(XMM @p s1, @p rm). A register @p rm goes through
    /// xmm_cache_rr (with @p xor_zero_idiom, `rm == s1` is a plain zero); a
    /// memory one is one checked 16-byte load into V1, aligned unless VEX.
    /// False (nothing emitted) when the cache cannot take it.
    [[nodiscard]] bool emit_xmm_cache_binop(const DecodedInstruction& instr,
                                            const Operand& rm, u64 next_rip,
                                            u32 enc, u8 d, u8 s1,
                                            bool xor_zero_idiom);
    /// The V register holding a legacy-SSE xmm/m128 source (V1 for memory),
    /// for a lowering that then builds XMM @p dst_xmm in its cache register.
    [[nodiscard]] std::optional<u8> xmm_cache_rm_source(
        const DecodedInstruction& instr, const Operand& rm, u8 dst_xmm,
        u8 src1_xmm, u64 next_rip);
    [[nodiscard]] bool xmm_cache_fits(u8 a, u8 b = 0, u8 c = 0) const noexcept {
        return xmm_cache_on() && a < kXmmCacheCount && b < kXmmCacheCount &&
               c < kXmmCacheCount;
    }
    void push_cold_mem_stub(ColdMemStub stub);

    // ---- VITREO_JIT_XMM_DSE: dead write-through elimination ------------
    // A cache-aware lowering's STR Q of XMMd to CpuState is DEAD when a later
    // one in the same block stores XMMd in full again and nothing between
    // the two can observe CpuState's copy. emit_xmm_wt_store records each
    // such pair as a candidate; xmm_dse_resolve (before the cold tail is
    // laid down) checks every word between the two, keeps only provably
    // unobservable pairs, and turns the earlier store into a NOP. CpuState
    // then lags V(16+d) inside the pair, so:
    //  * every cold memory / alignment stub branched to from inside a pair
    //    first stores the cache registers live at its site (xmm_flush);
    //  * a fault inside a pair restores them from the signal context
    //    (JitFlagRecovery::xmm_in_v, linear_fault.cpp).
    // Anything else that could leave the block or read CpuState's XMMs
    // (a helper call, an exit branch, an unrecognised memory access, an
    // instruction without a fault site) inside a pair refuses it.
    struct XmmDseKill {
        u32 old_pos;
        u32 new_pos;
        u8 xmm;
    };
    std::vector<XmmDseKill> m_xmm_dse_kills;
    std::array<u32, kXmmCacheCount> m_xmm_wt_pos{};
    u16 m_xmm_wt_pending{0};
    bool m_xmm_dse_resolved{false};
    bool m_xmm_dse_site_overflow{false};
    /// STR Q V(16+d) -> CpuState XMMd, recorded for dead-store elimination.
    void emit_xmm_wt_store(u8 d);
    void xmm_dse_forget(u16 mask) noexcept {
        m_xmm_wt_pending = static_cast<u16>(m_xmm_wt_pending & ~mask);
    }
    void xmm_dse_reset_block() noexcept {
        m_xmm_dse_kills.clear();
        m_xmm_wt_pending = 0;
        m_xmm_dse_resolved = false;
        m_xmm_dse_site_overflow = false;
    }
    /// Validate the candidates and apply the survivors (see above).
    void xmm_dse_resolve();
    /// XMMs whose CpuState copy is stale at hot word @p pos.
    [[nodiscard]] u16 xmm_dse_dirty_at(usize pos) const noexcept;
    /// STR Q every cache register in @p mask to its CpuState slot.
    void emit_xmm_dse_flush(u16 mask);
    /// VITREO_JIT_NATIVE_CVTSI2SD: SCVTF of X/W(REG_SCRATCH2) into XMM
    /// @p dst_xmm's low qword (ops/sse64.cpp).
    void emit_cvtsi2sd_native(u8 dst_xmm, bool src64);
    /// The current instruction's last effective address (emit_ea64 /
    /// emit_compute_ea64) is RSP-based in the default segment.
    bool m_last_ea_stack{false};
    /// The current instruction is a non-temporal MOVNT* m128 store.
    bool m_vec_nontemporal{false};
    /// The 16-byte store being emitted is MOVUPS, MOVUPD or MOVDQU, whose
    /// atomicity no x86 processor promises (emit_vector_store_x17).
    bool m_vec_store_splits{false};
    /// The block branches back into itself.
    bool m_vec_store_in_loop{false};
    [[nodiscard]] static bool ea_is_stack(const MemoryOperand& mem) noexcept;
    // A native register copy leaves V0 equal to both its written destination
    // and unchanged source. This value-equivalence expires after one x86
    // instruction; it is not a persistent architectural alias.
    u8 m_xmm_v0_alias_in{0xFF};
    u8 m_xmm_v0_alias_out{0xFF};
    // One-instruction x87 write-through forwarding.  A whitelisted producer
    // still commits the complete architectural ST(0) image; D0 merely mirrors
    // the same binary64 value for the adjacent consumer.  W6 is the emitted
    // runtime-valid bit because a compiled native stencil can still divert to
    // the helper for PC modes, stack faults, and special values.
    bool m_x87_d0_forward_in{false};
    bool m_x87_d0_forward_out{false};
    /// Where that runtime-valid bit lives from the producer's last word to
    /// the adjacent consumer's test. A 32-bit block keeps it in W6. In an x64
    /// block X6 is R9's home (kStdHighPins64) and every other scratch is
    /// written by the x87 guard between two instructions, so the bit lives in
    /// JitContext::x87_d0_valid: emit_x87_d0_valid_set stores it, and
    /// emit_x87_d0_valid_load reads it into W16 for the consumer's CBNZ.
    [[nodiscard]] u8 x87_d0_valid_reg() const noexcept {
        return m_block_is_64bit ? u8{16} : u8{6};
    }
    void emit_x87_d0_valid_set(u32 valid);
    void emit_x87_d0_valid_load();
    bool m_current_original_vex{false};

    // ---- VEX.256 lane-split emission state ----
    // A 256-bit VEX element-wise form is lowered by running the existing
    // 128-bit lowering TWICE: once over XMM[dst/srcs] and once over
    // AvxState::ymm_high[...]. m_vec_lane_split suppresses the generic VEX
    // bridge at the top of compile_sse for the re-entrant calls (the bridge's
    // merge copy and high-lane zero must not run per lane); m_vec_hi_lane
    // selects which 128-bit half vec_off() names.
    bool m_vec_lane_split{false};
    bool m_vec_hi_lane{false};

    /// CpuState byte offset of the 128-bit half of YMM[reg] currently being
    /// emitted. Identical to xmm_u64_off(reg, 0) outside a lane split.
    /// (Defined in ops/sse.cpp -- the offset helpers live in jit_helpers.hpp,
    /// which includes this header.)
    [[nodiscard]] u32 vec_off(u8 reg) const noexcept;

    /// Drives the two-pass emission for an allowlisted VEX.256 form.
    bool compile_vex256_lane_split(const DecodedInstruction& instr,
                                   u64 instr_rip, u64 next_rip, bool is_last);

    /// The generic VEX.128 AVX/SSE bridge (compile_sse, and compile_64bit's
    /// copy) runs a two-operand legacy lowering after DEST := SRC1. For a
    /// memory source that merge copy would commit before the read, so the
    /// bridge first proves operands[mem_index] readable with checked loads
    /// in ascending order (the first faulting byte is the one the lowering
    /// would report). False when the operand width has no probe; nothing is
    /// emitted then. Defined in ops/sse.cpp.
    bool emit_vex_bridge_source_probe(const DecodedInstruction& instr,
                                      int mem_index, u64 next_rip);
    /// Set once this instruction's probe is emitted. A bridge that declines
    /// after its probe leaves the probe in place (it is a pure checked read,
    /// and resizing past it would orphan its fault-path bookkeeping); the
    /// next bridge tried for the same instruction then emits no second one.
    /// Cleared at the start of every compile_instruction.
    bool m_vex_bridge_source_proven{false};

    // The block hands an instruction to the interpreter with its decoded
    // record. The records are written when the block is placed, so its
    // emitted words alone are not the whole translation: the translation
    // store and an image leave such a block out.
    bool m_has_predecoded_delegate{false};

    /// One interpreter delegate of the block being compiled: the word that
    /// loads the record's address, and the record.
    struct DelegateSite {
        usize word;
        DecodedInstruction insn;
    };
    std::vector<DelegateSite> m_delegate_sites;
    /// First word of the room reserve_delegate_records() made.
    usize m_delegate_records_pos{0};
    /// What a delegate emits for that load until the record has an address:
    /// ADR X2, #0, which nothing else emits.
    static constexpr u32 kDelegateRecordLoad = 0x10000002u;

    void note_delegate_site(const DecodedInstruction& insn);
    /// Make room behind the block's last word for the records of its
    /// delegates.
    void reserve_delegate_records();
    /// Write the records into the placed block and point the delegates at
    /// them. @p base, @p split_bytes and @p cold_delta_bytes are the
    /// block's placement.
    void write_delegate_records(u8* base, u32 split_bytes,
                                u32 cold_delta_bytes);

    // Storage for compiled blocks.
    //
    // A deque, not a vector: both `compile()` and the memo-reuse path do
    // `push_back(...); return &m_compiled_blocks.back();`, so a vector's
    // reallocation would dangle every CompiledBlock* handed out earlier.
    // Nothing here needs contiguity, and deque guarantees references stay
    // valid across push_back. (The `erase_if` in the arena reclaim path still
    // invalidates, but that runs under m_compile_mutex at a drained safe
    // point where no executor holds a record.) Harmless while this is
    // thread-local and each pointer is consumed immediately -- but it is a
    // landmine directly in the path of sharing records across threads.
    std::deque<CompiledBlock> m_compiled_blocks;

