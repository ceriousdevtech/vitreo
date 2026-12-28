// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compiler_direct_links.hpp
/// @brief Block finalization, direct-link patch-site records, execute-time TLS slots and memory-cache revalidation.
///
/// NOT a standalone header: a slice of class JitCompiler's body, textually
/// included by jit_compiler.hpp inside the class definition (access on
/// entry: private). Include <core/cpu/jit/jit_compiler.hpp> instead.
#ifndef VITREO_JIT_COMPILER_CLASS_BODY
#error "jit_compiler_direct_links.hpp is part of JitCompiler's body; include <core/cpu/jit/jit_compiler.hpp>"
#endif

    /// Finalize code buffer into executable memory
    CompiledBlock* finalize_code(const BasicBlock& block,
                                 const JitCompileMemo::CompiledKey* compiled_key);
    /// What a block's precise-RIP map is made from: the emitted words of each
    /// instruction and how to get back to it from one of them.
    struct RipSiteSource {
        GuestAddr start_addr{0};
        bool is_64bit{false};
        std::span<const u32> arm_pos;     ///< first word of each instruction
        std::span<const u32> arm_end;
        std::span<const u64> rips;
        std::span<JitFlagRecovery> flags; ///< the plans are merged into these
        std::span<const i8> rsp_undo;
        std::span<const StencilFlagRecovery> plans;
        std::span<const LeanVariantRange> lean;
        JitPinMap pins{kNoJitPins};
    };
    /// The source for the block at @p start_addr emitted as @p em; @p lean
    /// holds what it points to.
    static RipSiteSource rip_sites_of(StoredEmission& em, GuestAddr start_addr, bool is_64bit,
                                      std::vector<LeanVariantRange>& lean);
    /// Those sites in code order, with a split block's cold part where it was
    /// placed. Returns their number; @p sites may be longer.
    static u32 collect_rip_sites(const RipSiteSource& from, bool split, u32 split_bytes,
                                 u32 cold_delta_bytes, std::vector<JitRipSite>& sites);
    /// finalize_code's precise-RIP publication for code placed at @p mem:
    /// collect_rip_sites (in m_rip_sites_scratch), then
    /// publish_jit_rip_block. Returns whether a map
    /// was published; @p needs_metadata says whether one was needed.
    bool publish_block_rip_map(const BasicBlock& block, void* mem, usize code_size,
                               bool split, u32 split_bytes, u32 cold_delta_bytes,
                               usize cold_size, u32& rip_site_count, bool& needs_metadata);
    /// finalize_code's phases (jit_finalize.cpp).
    struct FinalizePlacement;
    void report_branch_reach_decline(const BasicBlock& block);
    bool place_block_code(const BasicBlock& block, FinalizePlacement& placed);
    void write_placed_code(const BasicBlock& block, FinalizePlacement& placed);
    void report_rip_map_failure(const BasicBlock& block, void* mem, usize code_size,
                                u32 rip_site_count);
    void record_native_pc_maps(const BasicBlock& block, const FinalizePlacement& placed,
                               bool metadata_published, u32 rip_site_count);
    CompiledBlock* publish_compiled_block(const BasicBlock& block,
                                          const JitCompileMemo::CompiledKey* compiled_key,
                                          const FinalizePlacement& placed,
                                          bool metadata_published, u32 rip_site_count);

public:
    /// Shared translation images (translation_image.hpp).
    /// Emit @p block as image code: no memo, claim, store or placement.
    /// True with the words and metadata in @p out when they are shareable.
    [[nodiscard]] bool compile_for_image(const BasicBlock& block, StoredEmission& out);
    /// The image-mode identity this compiler would give an image of
    /// @p is_64bit blocks: config hash, pin layout, IR policy, emitter flags.
    void image_identity(bool is_64bit, u64& cfg_hash, u64& pin_layout, u32& ir_policy,
                        u32& flags);
    /// One block of an image being built: the guest bytes it was emitted
    /// from and its image-mode emission (compile_for_image).
    struct ImageBlockInput {
        u64 addr{0};
        std::vector<u8> guest_bytes;
        StoredEmission emission;
    };
    /// Lay @p blocks (sorted by address) out as an image: code words, links
    /// between two of its blocks resolved and guarded by the image link
    /// token, tables (header from @p header, entries, guest bytes, metadata).
    /// Blocks are placed split as in the arena (image_split_enabled): hot
    /// parts packed together, cold parts at the top of the same 32 KiB
    /// window. False when nothing could be laid out.
    [[nodiscard]] static bool build_image_payload(std::vector<ImageBlockInput>& blocks,
                                                  const timage::TableHeader& header,
                                                  std::vector<u8>& code,
                                                  std::vector<u8>& tables);
    /// Dispatcher miss: adopt the block at @p addr from a registered image
    /// (no copy, no finalize). nullptr when no image holds it or it does not
    /// match this process exactly.
    CompiledBlock* adopt_from_image(GuestAddr addr, bool is_64bit, BasicBlock& out);
    /// VITREO_JIT_IMAGE_SPLIT (default on): image blocks are placed split.
    [[nodiscard]] static bool image_split_enabled() noexcept;
    /// VITREO_JIT_IMAGE_TIERUP: adopt_from_image declines identities this
    /// process found hot, so their miss compiles tier 1.
    [[nodiscard]] static bool image_tierup_enabled() noexcept;
    /// Image adoptions declined that way (tests, diagnostics).
    static std::atomic<u64> s_image_tierup_bypassed;
    /// VITREO_JIT_IMAGE_COUNT_FIRST: adopt_from_image declines an uncounted
    /// tier-0 image block whose private compile would be counted.
    [[nodiscard]] static bool image_count_first_enabled() noexcept;
    static std::atomic<u64> s_image_count_first_bypassed;
    /// An unbound (branched-over) tier-0 entry-counter site within the first
    /// @p n words of @p w: the code is an uncounted tier 0.
    [[nodiscard]] static bool has_unbound_tier_site(const u32* w, usize n) noexcept;
    /// An image covering [base, base + size) was withdrawn: fail closed every
    /// private direct link into it. With @p last, also drop every thread's
    /// return predictors.
    static void withdraw_image_links(GuestAddr base, usize size, bool last) noexcept;

private:

    /// Direct-edge metadata recorded while emitting linked tails -- one entry
    /// PER constant forward edge, not one per block. Offsets are into the ARM
    /// stream, not host heap, so memo reuse stays safe. The original design
    /// allowed exactly one slot per block (the mid-block Jcc taken edge);
    /// every JMP rel / CALL rel / terminal-Jcc leg paid the 11-word L1 probe
    /// per hop instead of a patched B -- measured as most of the gap to
    /// the host x86 runner on the control-flow kernels.
    std::vector<JitCompileMemo::DirectLinkMeta> m_emit_links;

    /// Emit one generation-guarded patchable direct-branch slot for
    /// @p target and record it in m_emit_links. Falls through (both on
    /// generation mismatch and while unpatched) to whatever is emitted next.
    /// No-op unless @p edge is enabled in link_edge_mask() and the edge is
    /// guest-FORWARD. Flag-neutral: the sequence is LDR/MOVZ/EOR/CBNZ
    /// plus the patched B, so a Carried edge's live PSTATE crosses it intact.
    ///
    /// @p cold_fallback non-null and image_cold_link_fallback(): the image
    /// form instead, LDR W17,[X20,#image_link_token] + CBZ W17 (+ the hop
    /// budget) + the B site, whose fallback branches are left for the caller
    /// to aim at a cold arm and are appended to @p cold_fallback. An image
    /// is never patched after it is built, so its slot only ever needs the
    /// image token; build_image_payload patches the B of an in-image edge.
    ///
    /// True when the slot counted the hop ahead of its guard: whatever runs
    /// on the fallthrough must first take that count back (SUB W22, #1).
    [[nodiscard]] bool emit_direct_link_slot(u64 target, LinkEdge edge,
                                             std::vector<ColdArmEntry>* cold_fallback = nullptr);

    /// link_edge_enabled(), and CALL rel in translation-image emission
    /// (VITREO_JIT_IMAGE_CALL_LINK). CallRel stays off in the arena by
    /// measurement (its slots are patched at run time there); an image's are
    /// linked once, by build_image_payload, inside the image, so a CALL
    /// whose callee the image holds needs no L1 probe.
    [[nodiscard]] static bool slot_edge_enabled(LinkEdge edge) noexcept;

    /// Whether a direct-link slot emitted now takes the image form with a
    /// cold fallback: image emission, VITREO_JIT_IMAGE_COLD_LINK_FALLBACK,
    /// a deferrable arm, and no link-miss flag store pending (the fallback
    /// would publish it from the end-of-block emitter state).
    [[nodiscard]] bool image_cold_link_fallback() const noexcept;
    /// Arena code: the generation-form slot's fallback goes to the caller's
    /// cold arm as well (VITREO_JIT_COLD_LINK_FALLBACK).
    [[nodiscard]] bool arena_cold_link_fallback() const noexcept;

    /// Emits the compact image slot's guard words (see emit_direct_link_slot)
    /// for @p target and appends their fallback branches to @p cold_fallback.
    void emit_image_link_slot(u64 target, bool backward_edge,
                              std::vector<ColdArmEntry>& cold_fallback);

    /// Handoff of a block's recorded edges from compile() /
    /// try_adopt_shared_block() to link_published_block(), which consumes
    /// and erases the entry. Transient: holds at most the blocks between
    /// those two points, never one entry per live block.
    std::unordered_map<GuestAddr, std::vector<JitCompileMemo::DirectLinkMeta>> m_direct_links;
    /// The last handoff node link_published_block consumed, kept (with its
    /// vector's capacity) for the next adoption to refill: a thread over its
    /// cache capacity re-adopts a block per eviction, and each one used to
    /// malloc and free a node and an edge vector.
    decltype(m_direct_links)::node_type m_direct_links_spare;
    /// Copy target for the record try_adopt_shared_block reads under the memo
    /// lock. Reused so the copy keeps its edge vector's capacity.
    JitCompileMemo::CompiledRecord m_adopt_record;
    /// Hand @p links to m_direct_links[@p addr] (replacing any entry),
    /// leaving @p links holding spare capacity.
    void stage_direct_links(GuestAddr addr,
                            std::vector<JitCompileMemo::DirectLinkMeta>& links);

    /// One recorded direct-edge slot: a source block's patchable B waiting
    /// for (or already patched to) its target.
    struct DirectPatchSite {
        void* code{nullptr};
        u64 expected_pin_layout{0};
        // Chunk generation of `code`: the site is dead once its chunk is
        // retired, and must never be written again after that.
        u64 arena_generation{0};
        u32 patch_offset{0};
        u32 gen_offset{0};
    };
    /// link_published_block's sites into one target (reused allocation).
    std::vector<DirectPatchSite> m_own_sites;

    /// A small number for a pin layout, the same on every thread; 0 when
    /// there are too many. And the layout it stands for.
    [[nodiscard]] static u16 link_pin_layout_index(u64 layout) noexcept;
    [[nodiscard]] static u64 link_pin_layout(u16 index) noexcept;

    /// A DirectPatchSite as it is kept: one per edge per thread, for as long
    /// as the source code is live.
    struct StoredPatchSite {
        u64 code_and_layout{0};  ///< the address in the low 48 bits
        u32 generation{0};       ///< pack_code_generation
        u16 patch_words{0}, gen_words{0};

        [[nodiscard]] void* code() const noexcept {
            return reinterpret_cast<void*>(code_and_layout & kCodeBits);
        }
        [[nodiscard]] DirectPatchSite site() const noexcept {
            return {code(), link_pin_layout(static_cast<u16>(code_and_layout >> 48)),
                    unpack_code_generation(generation), patch_words * 4u, gen_words * 4u};
        }
        /// False when @p s does not fit.
        [[nodiscard]] bool store(const DirectPatchSite& s) noexcept {
            const u64 at = reinterpret_cast<uintptr_t>(s.code);
            const u16 layout = link_pin_layout_index(s.expected_pin_layout);
            if ((at & ~kCodeBits) != 0 || layout == 0 || (s.patch_offset | s.gen_offset) >= 1u << 18) {
                return false;
            }
            code_and_layout = at | u64{layout} << 48;
            generation = pack_code_generation(s.arena_generation);
            patch_words = static_cast<u16>(s.patch_offset / 4);
            gen_words = static_cast<u16>(s.gen_offset / 4);
            return true;
        }
        static constexpr u64 kCodeBits = (u64{1} << 48) - 1;
    };
    static_assert(sizeof(StoredPatchSite) == 16);

    /// Every site this thread recorded against one target address, plus
    /// what a PATCHED edge into that target keeps alive. The retains are a
    /// function of the TARGET only, so they live here once rather than in
    /// each site.
    ///
    /// The first site is inline because nearly every target has exactly
    /// one source edge; further sites spill to a heap vector behind one
    /// pointer. A program's threads hold millions of these between them.
    struct DirectPatchTarget {
        StoredPatchSite first{};
        std::unique_ptr<std::vector<StoredPatchSite>> more;
        // A patched source can outlive the target's per-thread BlockCache
        // entry. Every guest page with one of the target's first
        // retained_bytes bytes stays registered as JIT code, with the lines
        // they cover, until the last site for the target is retired, so a
        // later guest rewrite still advances the executable/link generation
        // instead of leaving the embedded host target apparently current.
        // Zero means nothing is retained.
        u32 retained_bytes{0};

        [[nodiscard]] bool empty() const noexcept { return first.code_and_layout == 0; }
        [[nodiscard]] usize size() const noexcept {
            return empty() ? 0 : 1 + (more ? more->size() : 0);
        }
        template <typename F>
        void for_each(F&& fn) const {
            if (empty()) return;
            fn(first.site());
            if (more) {
                for (const StoredPatchSite& stored : *more) fn(stored.site());
            }
        }
        /// False when the site cannot be kept.
        [[nodiscard]] bool push(const DirectPatchSite& site) {
            StoredPatchSite stored;
            if (!stored.store(site)) return false;
            if (empty()) {
                first = stored;
                return true;
            }
            if (!more) more = std::make_unique<std::vector<StoredPatchSite>>();
            more->push_back(stored);
            return true;
        }
        /// Drop every site for which @p dead returns true.
        template <typename F>
        void erase_if(F&& dead) {
            if (empty()) return;
            if (more) {
                std::erase_if(*more, [&](const StoredPatchSite& s) { return dead(s.site()); });
                if (more->empty()) more.reset();
            }
            if (dead(first.site())) {
                if (!more) {
                    first = StoredPatchSite{};
                } else {
                    first = more->back();
                    more->pop_back();
                    if (more->empty()) more.reset();
                }
            }
        }
    };
    static_assert(sizeof(DirectPatchTarget) == 32,
                  "one DirectPatchTarget is held per link target per thread");
    PartedMap<GuestAddr, DirectPatchTarget> m_direct_patch_targets;

    /// Source code (address + chunk generation) whose edges this thread has
    /// recorded in m_direct_patch_targets. A source's sites leave the table
    /// only when its chunk dies (synchronize_arena_generation prunes both) or
    /// with the whole table, so a re-adopted source -- the same code, hence
    /// the same edges -- is already recorded. Checking here is O(1); a walk of
    /// each target's list for duplicates would be quadratic in the callers of
    /// a popular target (all functions a JavaScript engine compiles call the
    /// same builtins).
    struct RecordedSource {
        const void* code{nullptr};
        u64 arena_generation{0};
    };
    /// Open addressing (linear probe, power-of-two capacity, at most three
    /// quarters full): one allocation per growth, none per source -- the
    /// per-block allocation budget (tests/cpu/test_jit_memory_footprint.cpp)
    /// has no room for a node per block.
    class RecordedSourceTable {
    public:
        /// True when @p s was not present (and is now).
        bool insert(const RecordedSource& s) {
            if ((m_size + 1) * 4 > m_slots.size() * 3) {
                rehash(m_slots.empty() ? 8 : m_slots.size() * 2);
            }
            if (!place(stored(s))) return false;
            ++m_size;
            return true;
        }
        /// Drop every source @p dead accepts; rebuilds the table.
        template <typename F>
        void erase_if(F&& dead) {
            std::vector<Stored> keep;
            keep.reserve(m_size);
            for (const Stored& s : m_slots) {
                if (s.code_low != 0 &&
                    !dead(RecordedSource{reinterpret_cast<const void*>(
                                             u64{s.code_high} << 32 | (s.code_low & ~1u)),
                                         unpack_code_generation(s.generation)})) {
                    keep.push_back(s);
                }
            }
            m_slots.assign(m_slots.size(), Stored{});
            m_size = 0;
            for (const Stored& s : keep) {
                (void)place(s);
                ++m_size;
            }
        }
        void clear() noexcept {
            m_slots.clear();
            m_slots.shrink_to_fit();
            m_size = 0;
        }
        void prefetch(usize hash) const noexcept {
            if (!m_slots.empty()) __builtin_prefetch(&m_slots[hash & (m_slots.size() - 1)], 1);
        }
        [[nodiscard]] usize size() const noexcept { return m_size; }
        static usize hash(const RecordedSource& s) noexcept { return hash(stored(s)); }

    private:
        /// Twelve bytes: a program's threads hold millions between them.
        struct Stored {
            u32 code_low{0};  ///< bit 0 set, which no code address has: 0 is a free slot
            u32 code_high{0};
            u32 generation{0};
            bool operator==(const Stored&) const = default;
        };
        static Stored stored(const RecordedSource& s) noexcept {
            const u64 at = reinterpret_cast<uintptr_t>(s.code);
            return {static_cast<u32>(at) | 1u, static_cast<u32>(at >> 32),
                    pack_code_generation(s.arena_generation)};
        }
        static usize hash(const Stored& s) noexcept {
            u64 h = (u64{s.code_high} << 32 | s.code_low) ^
                    (s.generation * 0x9E3779B97F4A7C15ull);
            h ^= h >> 29;
            h *= 0xBF58476D1CE4E5B9ull;
            h ^= h >> 32;
            return static_cast<usize>(h);
        }
        bool place(const Stored& s) {
            const usize mask = m_slots.size() - 1;
            for (usize i = hash(s) & mask;; i = (i + 1) & mask) {
                if (m_slots[i].code_low == 0) {
                    m_slots[i] = s;
                    return true;
                }
                if (m_slots[i] == s) return false;
            }
        }
        void rehash(usize capacity) {
            std::vector<Stored> old;
            old.swap(m_slots);
            m_slots.assign(capacity, Stored{});
            for (const Stored& s : old) {
                if (s.code_low != 0) (void)place(s);
            }
        }
        std::vector<Stored> m_slots;
        usize m_size{0};
    };
    /// In 16 parts, for PartedMap's reason.
    class RecordedSourceSet {
    public:
        bool insert(const RecordedSource& s) {
            return m_parts[RecordedSourceTable::hash(s) >> 60].insert(s);
        }
        void prefetch(const RecordedSource& s) const noexcept {
            const usize hash = RecordedSourceTable::hash(s);
            m_parts[hash >> 60].prefetch(hash);
        }
        template <typename F>
        void erase_if(F&& dead) {
            for (auto& part : m_parts) part.erase_if(dead);
        }
        void clear() noexcept {
            for (auto& part : m_parts) part.clear();
        }

    private:
        std::array<RecordedSourceTable, 16> m_parts;
    };
    RecordedSourceSet m_recorded_link_sources;

    /// Fetch the table entries that linking the block at @p addr is going to
    /// read. A first run links a block once, and in a large program none of
    /// them is in any cache by then: asked for while the block is still being
    /// placed, they arrive together instead of one after the other.
    void prefetch_link_entries(
        GuestAddr addr, const RecordedSource& source,
        std::span<const JitCompileMemo::DirectLinkMeta> links) const noexcept {
        m_direct_patch_targets.prefetch(addr);
        if (links.empty()) return;
        m_recorded_link_sources.prefetch(source);
        for (const JitCompileMemo::DirectLinkMeta& link : links) {
            m_direct_patch_targets.prefetch(link.target);
        }
    }

    /// Release the page retains and IR reference @p target holds. Does not
    /// touch its sites.
    void release_patch_target_retains(GuestAddr target,
                                      DirectPatchTarget& entry) noexcept;

    void release_direct_link_targets() noexcept;

    /// This thread's arena lease state (JitCodeArena::ArenaReadLease::
    /// thread_state()), resolved on the first execute(). See there.
    JitCodeArena::ArenaReadLease::ThreadState* m_arena_tls{nullptr};
    /// The other thread_local slots execute() touches on every dispatched
    /// block, resolved alongside m_arena_tls under the same ownership rule.
    /// On Darwin every thread_local access is a `_tlv_get_addr` call; these
    /// four were ~1% of a game thread's time in the dispatcher.
    JitCompiler** m_tls_execute_jit{nullptr};
    u64* m_tls_last_block_pc{nullptr};
    bool* m_tls_jit_writable{nullptr};
    volatile JitCrashBreadcrumbs* m_tls_crash{nullptr};

    /// See jit_compiler.cpp: execute()'s per-entry cache revalidation, also
    /// run by the scalar memory helpers through jit_revalidate_memory_caches.
    void revalidate_memory_caches();
    /// Out of line so the no-change path above, run on every scalar helper
    /// call, does not reserve the one-ring scratch buffer on its stack.
    [[gnu::noinline, gnu::cold]] void
    drain_protect_shootdowns(u64 protect_snapshot);
    friend void jit_revalidate_memory_caches(JitContext* ctx) noexcept;

