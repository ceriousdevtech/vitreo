// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_translation_store.hpp
/// @brief Per-compiler state of the persistent translation store
///        (translation_store.hpp): host-address relocations recorded while
///        emitting, and the capture/restore of everything finalize_code reads.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_translation_store.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

private:
    /// emit_mov_imm64 for an absolute HOST address (a helper function the
    /// block calls). Emits exactly the words emit_mov_imm64 would, and records
    /// where they are so a stored copy can be relocated into a process whose
    /// image slide differs.
    void emit_host_addr_imm64(u8 arm_reg, i64 value);
    /// The block bakes a host value no relocation describes (a heap pointer,
    /// a per-process helper page, a diagnostic): never store it.
    void note_unrelocatable_host_bake() noexcept { m_ts_unrelocatable = true; }

    /// Host-address MOV runs of the block being emitted, in m_code_buf words.
    std::vector<StoredHostReloc> m_ts_relocs;
    bool m_ts_unrelocatable{false};
    /// > 0 while m_code_buf holds code emitted outside the block (shared
    /// stubs, late lazy-cold stubs): no relocation is recorded for it.
    u32 m_ts_foreign_emission{0};
    /// Process-wide stubs the block being emitted asked for (stored_stub
    /// bits, StoredMemHelper): its words reach them through JitContext.
    u32 m_ts_stubs{0};
    std::vector<StoredMemHelper> m_ts_mem_helpers;
    void ts_note_stub(u32 bit) noexcept { m_ts_stubs |= bit; }
    void ts_note_mem_helper(u32 helper_off, int width, bool is_store);
    /// The guest code of the block being compiled as a record names it
    /// (StoredKey::code_size bytes), and a scratch buffer.
    std::vector<u8> m_ts_code;
    std::vector<u8> m_ts_scratch;
    /// Read [addr, addr + size) into @p code, then the state of its pages.
    [[nodiscard]] GuestImageRegistry::Pages ts_read_code(GuestAddr addr, u32 size,
                                                         std::vector<u8>& code,
                                                         GuestImageIdentity& image) const;
    /// Fill m_ts_code for @p block and return it: its bytes on clean pages,
    /// their digest on ones the program wrote (@p unpacked). Null when no
    /// record can name it.
    [[nodiscard]] const u8* ts_name_code(const BasicBlock& block, GuestImageIdentity& image,
                                         bool& unpacked);
    /// A counted tier-0 translation of unpacked code: not stored, not looked
    /// for. Adopting a record takes about as long as compiling tier 0 (7-14 us
    /// against 8), and these were 78% of a large game's records. Its tier 1
    /// takes ten times that, and a stored one spares tier 0 as well.
    [[nodiscard]] static bool ts_passing_tier0(const StoredKey& key) noexcept {
        return (key.flags & (StoredKey::Unpacked | StoredKey::TierDeclined)) ==
                   StoredKey::Unpacked &&
               (key.ir_policy & kIrKeyTier0) != 0;
    }
    /// Whether the code @p digest names is what @p block was compiled from.
    /// Nothing else says so for a page that can be written: the decode, the
    /// digest and the store each read it at another time.
    [[nodiscard]] bool ts_code_as_compiled(const StoredKey& key, const u8* digest,
                                           const BasicBlock& block);
    /// Add the parts of the trace outside the block to @p out. False when one
    /// is not code of the block's own image, or no longer the code that was
    /// compiled: such a trace is not stored.
    [[nodiscard]] bool ts_capture_parts(const StoredKey& key, StoredEmission& out);
    /// Whether every part of @p in still has the bytes it was compiled from.
    /// @p pages holds their pages until finalize_code has filed the parts.
    [[nodiscard]] bool ts_parts_current(const StoredKey& key, const StoredEmission& in,
                                        ContPlanPages& pages);
    /// Publish every stub @p in names into this process and this context,
    /// as the emitter would have. False when one cannot be.
    [[nodiscard]] bool ts_publish_stubs(const StoredEmission& in);
    /// The published linear64 cold-memory helper the emitter would select
    /// for (helper_off, width, is_store) under this compiler's state, now in
    /// this context's slot; nullptr when the process has none yet.
    [[nodiscard]] void* adopt_scalar_mem_helper(u32 helper_off, int width,
                                                bool is_store);

    /// The record a lookup returned, and the fresh emission captured for
    /// storing or for shadow verification. Reused across compiles.
    StoredEmission m_ts_record;
    StoredEmission m_ts_fresh;
    /// Image emission (set_image_emit_thread): the last compile_attempt's
    /// words and metadata, and whether they can be shared as they are.
    StoredEmission m_image_capture;
    bool m_image_captured{false};
    bool m_image_shareable{false};
public:
    /// Why the last image emission was not shareable (0 = it was; 1 delegate
    /// stencils, 2 unrelocatable host value, 3 no live pins, 4 host
    /// relocation, 5 lazy cold slot, 6 two-word TSO site, 7 branch reach; 8 = the
    /// compile produced nothing).
    u32 m_image_decline{0};
private:
    /// Hash of m_cfg, computed once (part of every stored key).
    u64 m_ts_cfg_hash{0};
    /// How the last compile() was served, for the measurement counters.
    TranslationOutcome m_ts_outcome{TranslationOutcome::None};

    /// compile_attempt is serving compile_stored: the block carries no
    /// decode, so anything but a memo or store adoption returns nullptr
    /// (no fresh emission, no diagnostic counted twice).
    bool m_store_only{false};
    /// finalize_code's precise-RIP site list, reused across blocks.
    std::vector<JitRipSite> m_rip_sites_scratch;
    /// A store-only attempt drew the shadow-verification sample for this
    /// address; the decoded compile that follows verifies it instead.
    u64 m_ts_force_verify_addr{~u64{0}};

    /// The store key of @p block (in @p image, on pages the program wrote if
    /// @p unpacked) for the current compile state: every CompiledKey policy,
    /// the shape, and CompleteShape. TierDeclined is the caller's.
    void ts_fill_key(const BasicBlock& block, u64 code_hash, u64 pin_layout,
                     const GuestImageIdentity& image, bool unpacked, StoredKey& key);
    /// Before the memo key is formed: a counted tier-0 compile whose identity
    /// the store holds a TierDeclined record for is declined here, so this
    /// compile becomes the uncounted tier 0 that record serves.
    void ts_adopt_tier_decision(const BasicBlock& block, u64 code_hash,
                                bool pins_live, u64 pin_layout);

    void capture_emission(const BasicBlock& block, StoredEmission& out) const;
    /// Install @p in as if the emitter had just produced it. False when the
    /// record does not fit this compiler (sizes, pin layout).
    [[nodiscard]] bool restore_emission(const BasicBlock& block,
                                         StoredEmission& in);

public:
    /// Store-only adoption at a dispatcher block-cache miss, before any
    /// decode: for each shape the store's address index holds for
    /// (@p addr, @p is_64bit), rebuild the BasicBlock from the shape and run
    /// the ordinary memo/store adoption of compile() on it. On success @p out
    /// is that block (decoded array released, as after
    /// release_block_decoded) and the adopted CompiledBlock is returned for
    /// publish_compiled_block; the store verified key, guest bytes and MAC
    /// exactly as for a decoded compile. nullptr on any miss: the caller
    /// decodes and compiles as before.
    CompiledBlock* compile_stored(GuestAddr addr, bool is_64bit, BasicBlock& out);

private:
