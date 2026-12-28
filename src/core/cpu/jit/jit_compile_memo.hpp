// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file jit_compile_memo.hpp
/// @brief The process-wide store of already-compiled blocks.
///
/// Many guest threads execute the same code -- CRT init, schannel, winhttp,
/// kernel32 helpers -- so once any thread has compiled a self-contained block
/// at a guest address, every other thread can reuse the same arena pointer
/// instead of re-decoding and re-emitting it.
///
/// It is separate from JitCompiler for the same reason as JitCodeArena: this is
/// **process-wide state, and a compiler is not.** All of it is static and it
/// outlives every JitCompiler, so it must not be mixed with the per-block
/// emission state of that class.
///
/// The cut is between the STORE and the compiler's ADOPTION of what it finds.
/// Looking a block up, publishing one, purging records for an executable write
/// or a retired arena chunk, and the counters over all of that are here.
/// `try_adopt_shared_block()` and `link_adopted_block()` stay on JitCompiler:
/// they fill in a BasicBlock and patch link tails, which is compiling, not
/// remembering.

#include <vitreo/common.hpp>
#include <core/cpu/decode/decoder.hpp>
#include <core/cpu/jit/block_cache.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/jit/jit_memo_lock.hpp>
#include <core/cpu/jit/packed_nodes.hpp>

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace vitreo::cpu::jit {

struct CompileFlightState;

/// Self-modifying-code demotion accounting: counts one block that is
/// interpreted from now on (defined in constructor_destructor.cpp).
void smc_note_demote() noexcept;

/// Drop every inline continuation compiled from @p memory (jit_direct_link.cpp).
void forget_inline_cont_sites(const GuestMemory* memory) noexcept;

/// The process-wide compiled-block store. All state is static.
class JitCompileMemo {
public:
    // ---- Process-wide compiled-block memo ----
    // Many worker threads execute the same guest code (CRT init, schannel,
    // winhttp, kernel32 helpers, …).  Without sharing, every thread re-decodes
    // and re-codegens those blocks, wasting CPU and arena bytes.
    // Once a fully self-contained block at guest VA `start_addr` has been
    // compiled by any thread, every other thread can reuse the same arena
    // pointer.
    //
    // Generated code reaches per-thread state through the pinned CpuState
    // (X19) and JitContext (X20), and what an interpreter delegate reads lies
    // in the arena behind the block's own code, so nothing in a translation
    // belongs to the thread that made it.
    //
    // Arena code is shared RX. Direct-link tails patch MOV immediates in
    // that shared copy (generation + arena target); they never embed a
    // heap pointer, so a memo reuse of the unpatched stream stays safe.
    // The store is split into kMemoShards shards (see Shard), each behind
    // its own reader/writer lock: the steady-state path (everything cached)
    // proceeds in parallel, and a first compile write-locks one shard only.
    //
    // OPT-IN: gtest tests reuse identical guest VAs across test cases for
    // different code. The key includes current code identity so those blocks
    // cannot alias when memoization is enabled. Defaults to OFF; the main
    // runtime turns it on once after process init.
    struct CompiledKey {
        GuestAddr start_addr;
        u64 code_hash;
        u64 pin_layout;
        u32 guest_size;
        bool is_64bit;
        bool native_ud2;
        bool forward_join_state;
        bool native_callret;
        // VITREO_JIT_CALL_CONT_INLINE: inline CALL continuations.
        bool call_cont_inline;
        // VITREO_JIT_NATIVE_CALLRET_ARENA: arena code on the native chain.
        bool native_callret_arena;
        // Every field after the guest-identity ones describes the OPTIMIZATION
        // POLICY the cached code was emitted under. The memo is process-wide,
        // so a policy missing from this tuple lets one configuration serve its
        // code to another and an A/B measures whichever arm compiled first.
        u32 ir_policy;
        // Accesses through the JIT view, which only a process that has it can
        // make (JitConfig::jit_view).
        bool jit_view;
        // L3: API-call tails carry the in-chain thunk stub
        // (JitCompiler::inchain_thunks_codegen) or the plain dispatcher
        // exit. The two codegen modes must never serve each other's code.
        bool inchain_thunks;
        // Cold-path residency variant (jit_compiler_cold_residency.hpp): the
        // recompile laid out from a cold-entry profile, without counters.
        // It never replaces the record it was profiled from.
        bool cold_residency;
        // Eager slow paths in a lazy-site process (cold_eager_requested):
        // a lazy translation of the block is exactly what must not be reused.
        bool cold_eager;
        // VITREO_JIT_TIER_RELAYOUT: emissions after a relayout never adopt
        // the scattered pre-relayout code.
        u32 relayout_epoch{0};

        bool operator==(const CompiledKey&) const = default;
    };
    struct CompiledKeyHash {
        usize operator()(const CompiledKey& key) const noexcept {
            usize hash = std::hash<GuestAddr>{}(key.start_addr);
            hash ^= std::hash<u64>{}(key.code_hash) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<u64>{}(key.pin_layout) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<u32>{}(key.guest_size) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.is_64bit) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.native_ud2) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.forward_join_state) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.native_callret) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.call_cont_inline) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.native_callret_arena) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<u32>{}(key.ir_policy) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<u32>{}(key.relayout_epoch) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.jit_view) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.inchain_thunks) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.cold_residency) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            hash ^= std::hash<bool>{}(key.cold_eager) + 0x9e3779b9u +
                    (hash << 6) + (hash >> 2);
            return hash;
        }
    };
    /// Coordinates only concurrent first misses. A completed wait does not
    /// acquire leadership: the caller first re-probes the ordinary memo, so
    /// every follower can adopt a successful publication in parallel.
    class CompilationClaim {
    public:
        CompilationClaim() = default;
        ~CompilationClaim();
        CompilationClaim(const CompilationClaim&) = delete;
        CompilationClaim& operator=(const CompilationClaim&) = delete;
        void acquire(GuestMemory& memory, const CompiledKey& key,
                     u32 instruction_count, u64 executable_generation);
        [[nodiscard]] bool waited() const noexcept { return m_waited; }
        [[nodiscard]] bool owns_claim() const noexcept { return m_state != nullptr; }
    private:
        std::shared_ptr<CompileFlightState> m_state;
        bool m_waited{false};
    };
    /// Narrow synchronization aid for deterministic contention regressions.
    /// Updated only when a caller actually waits, never on memo hits.
    [[nodiscard]] static usize compile_waiters_for_test() noexcept;

    /// Bound local compilations without the memo, and actual shared-code
    /// rewrites with it. Ordinary memoized compilations need no counter entry.
    static constexpr u32 kChurnRecompileLimit = 8;

    /// A GuestMemory is going away: forget every record that retains pages in
    /// it. Registered as GuestMemory's teardown hook, so the records can never
    /// release a page into a destroyed address space. Production has exactly
    /// one GuestMemory for the process lifetime; tests build many.
    static void forget_guest_memory(GuestMemory* memory) noexcept;

    struct DirectLinkMeta {
        u32 patch_offset{0};
        u32 gen_offset{0};
        u64 target{0};
    };
    /// A translation as the memo hands it out. Its pin layout is
    /// `CompiledKey::pin_layout`; its links are asked for on their own
    /// (CompiledTable::copy_links).
    struct CompiledFacts {
        void* code{nullptr};
        // The guest address space whose code pages this record retains
        // (see `retain_jit_code_page`). Null once that GuestMemory has been
        // torn down, at which point there is nothing left to release.
        GuestMemory* memory{nullptr};
        u64   arena_generation{0};
        u32   code_size{0};
        // Carried so a memo-reused block still reports its native instruction
        // count to the coverage telemetry. Without it, cross-thread reuse would
        // contribute zero to the denominator and inflate the delegate share.
        u32   native_insns{0};
        u32   link_code_offset{sizeof(u32)};
        u32   call_code_offset{std::numeric_limits<u32>::max()};
        // Decoded shape of the block this code was emitted from. A thread
        // that adopts the record from the shared table never decodes the
        // block itself, so the per-thread BasicBlock it publishes takes
        // these from here; the key already pins (address, bytes, size,
        // mode), of which the shape is a pure function.
        u32   instruction_count{0};
        u16   terminal_opcode{0};   ///< DIAGNOSTIC: opcode that ends the block
        bool  requires_protection_lease{false};
        bool  ends_with_branch{false};
        u16   cold_offset{0};       ///< CompiledBlock::cold_offset
        u16   cold_size{0};         ///< CompiledBlock::cold_size
        bool  has_delegate{false};  ///< CompiledBlock::has_delegate
    };
    /// The same with its links, as it is published and adopted.
    struct CompiledRecord : CompiledFacts {
        // Patchable direct-edge slots in `code` (byte offsets, one per
        // constant forward edge). Stored so a memo reuse can still patch the
        // shared arena copy -- never a heap pointer.
        std::vector<DirectLinkMeta> links;
    };

    struct CompiledEntry {
        CompiledKey key;
        CompiledFacts record;
        u32 number{0};  ///< the table's name for it
    };

    /// The translations of one shard by guest start address.
    ///
    /// A process keeps each one for its lifetime, and a large one has close
    /// to a million, so they are stored packed: what many share (the emission
    /// policy and the address space) is a number in a small table, and the one
    /// or two links most have lie in the entry. An address with more than one
    /// translation -- a recompile after an executable write, another tier --
    /// has them in a chain, oldest first.
    ///
    /// Visitors get an unpacked copy. The shard's lock guards the table: held
    /// shared for the const members, exclusively for the others.
    class CompiledTable {
    public:
        [[nodiscard]] bool empty() const noexcept { return m_index.size() == 0; }
        [[nodiscard]] bool contains(GuestAddr addr) const noexcept { return first(addr) != 0; }
        /// How many translations there are of @p addr.
        [[nodiscard]] usize count(GuestAddr addr) const noexcept {
            usize n = 0;
            for (u32 at = first(addr); at != 0; at = record(at).next) ++n;
            return n;
        }
        /// The translation whose key equals @p key.
        [[nodiscard]] bool find(const CompiledKey& key, CompiledEntry& out) const noexcept {
            for (u32 at = first(key.start_addr); at != 0; at = record(at).next) {
                const PackedRecord& candidate = record(at);
                if (candidate.code_hash != key.code_hash ||
                    candidate.guest_size != key.guest_size ||
                    m_common[candidate.common].key != policy_of(key)) {
                    continue;
                }
                unpack(at, out);
                return true;
            }
            return false;
        }
        template <typename F>
        void for_each_at(GuestAddr addr, F&& fn) const {
            CompiledEntry entry;
            for (u32 at = first(addr); at != 0; at = record(at).next) {
                unpack(at, entry);
                fn(std::as_const(entry));
            }
        }
        template <typename F>
        void for_each(F&& fn) const {
            CompiledEntry entry;
            m_index.for_each([&](u32 head) {
                for (u32 at = head; at != 0; at = record(at).next) {
                    unpack(at, entry);
                    fn(std::as_const(entry));
                }
            });
        }
        /// Replaces @p out by the links of @p entry, which is in the table.
        void copy_links(const CompiledEntry& entry,
                        std::vector<DirectLinkMeta>& out) const;

        /// Adds a translation. The table must not hold its key. False when
        /// there is no room for it.
        bool add(const CompiledKey& key, const CompiledRecord& added);
        /// Removes the translations of @p addr for which @p retire returns
        /// true. It is asked once for each.
        template <typename F>
        void erase_if(GuestAddr addr, F&& retire) {
            CompiledEntry entry;
            u32 previous = 0;
            for (u32 at = first(addr); at != 0;) {
                const u32 next = record(at).next;
                unpack(at, entry);
                if (retire(std::as_const(entry))) {
                    unchain(addr, previous, at);
                } else {
                    previous = at;
                }
                at = next;
            }
        }
        void clear() noexcept;

    private:
        /// What a translation shares with many others.
        struct Common {
            CompiledKey key;  ///< without its address, hash and size
            GuestMemory* memory;
            bool operator==(const Common&) const = default;
        };
        struct PackedLink {
            i32 target;       ///< from the block's start
            u16 patch_words;  ///< the offsets in instructions
            u16 gen_words;
        };
        static constexpr u32 kLinksInside = 2;
        /// PackedRecord::link_count: the links lie in LinkNodes from
        /// `first_link_node` on.
        static constexpr u8 kLinksOutside = 0xFF;
        struct PackedRecord {
            GuestAddr start_addr;
            u64 code_hash;
            void* code;
            u64 arena_generation;
            u32 next;  ///< translation of the same address, or 0
            u32 guest_size;
            u32 code_size;
            u32 native_insns;
            u32 link_code_offset;
            u32 call_code_offset;
            u32 instruction_count;
            u16 common;  ///< in m_common
            u16 terminal_opcode;
            u16 cold_offset;
            u16 cold_size;
            u8 requires_protection_lease : 1;
            u8 ends_with_branch : 1;
            u8 has_delegate : 1;
            u8 link_count;
            union {
                PackedLink links[kLinksInside];
                u32 first_link_node;
            };
        };
        static_assert(sizeof(PackedRecord) == 88,
                      "held per translation for the process lifetime");
        /// Links that are too many or too wide for their record.
        struct LinkNode {
            u32 next;
            u32 count;
            DirectLinkMeta links[5];
        };
        union Node {
            PackedRecord record;
            LinkNode links;
        };
        static_assert(sizeof(Node) == sizeof(PackedRecord));
        struct AddressOf {
            const NodePool<Node>& nodes;
            GuestAddr operator()(u32 number) const noexcept {
                return nodes.at(number).record.start_addr;
            }
        };

        [[nodiscard]] PackedRecord& record(u32 number) const noexcept {
            return m_nodes.at(number).record;
        }
        [[nodiscard]] u32 first(GuestAddr addr) const noexcept {
            return m_index.find(addr, AddressOf{m_nodes});
        }
        void unpack(u32 number, CompiledEntry& out) const noexcept;
        /// @p key without what a PackedRecord holds of it.
        [[nodiscard]] static CompiledKey policy_of(CompiledKey key) noexcept {
            key.start_addr = 0;
            key.code_hash = 0;
            key.guest_size = 0;
            return key;
        }
        /// Takes @p number out of the chain of @p addr and frees it.
        void unchain(GuestAddr addr, u32 previous, u32 number) noexcept;
        [[nodiscard]] bool pack_links(PackedRecord& into,
                                      const std::vector<DirectLinkMeta>& links);
        void free_links(const PackedRecord& of) noexcept;
        /// Its place in m_common; -1 when that is full.
        [[nodiscard]] i32 common_number(const CompiledKey& key, GuestMemory* memory);

        NodePool<Node> m_nodes;
        AddressIndex m_index;
        std::vector<Common> m_common;
    };

    // Count changes between compiled byte identities, process-wide. A writer
    // may restore the same executable version after invalidating it; repeated
    // invalidation alone must not permanently disable translation.
    // Counts saturate at kChurnRecompileLimit, which demotes the address.
    struct SmcRewriteCount {
        u64 last_generation{0};
        u64 last_code_hash{0};
        bool have_code_hash{false};
        u32 count{0};
    };

    /// Where records on a page start, and how far the longest of them reaches:
    /// a write next to them need not look any of them up.
    struct PageStart {
        i32 from_page;  ///< negative when they start on an earlier page
        u32 bytes;
        [[nodiscard]] GuestAddr start(GuestAddr page) const noexcept {
            return page + static_cast<GuestAddr>(static_cast<i64>(from_page));
        }
    };

    /// One slice of the store. Every record, its page-index entries and the
    /// rewrite history at its address live in the shard of the record's
    /// START PAGE (shard_index), so every per-address operation -- compile
    /// probe, cold adoption, SMC acceptance, publication -- takes exactly one
    /// shard lock, and blocks on one page share it. A single process-wide
    /// lock here becomes a handoff convoy in a process with many guest threads
    /// (measured with 70 threads: 11 parked on it at 11% CPU).
    ///
    /// Operations over the whole store visit shards in index order. Those
    /// that must be atomic over the store (clear_compile_memo,
    /// forget_guest_memory) hold every shard lock at once; no code path
    /// takes a second shard lock while holding one otherwise.
    struct alignas(128) Shard {
        JitMemoLock lock;
        /// Guest start address -> its translations. Answers the compile-time
        /// probe (exact key), the dispatcher's cold-path probe ("is any
        /// translation of the block at this RIP published?", asked before
        /// the block is decoded, when the full key is not yet known) and the
        /// page purge below.
        CompiledTable compiled;
        /// Arena generation -> addresses published in that generation.
        /// Each fresh bump allocation can publish once. Addresses removed by
        /// executable writes remain here until the generation retires, so the
        /// index is bounded by the code emitted into those arena chunks.
        std::unordered_map<u64, std::vector<GuestAddr>> arena_publications;
        /// Guest page -> start addresses of every record IN THIS SHARD
        /// touching it, so an executable write purges exactly the
        /// overlapping records instead of walking the whole table.
        std::unordered_map<GuestAddr, std::vector<PageStart>> pages;
        /// Ordered by address: releasing guest memory erases the histories of
        /// the released range (forget_churn_in_range), and a JIT guest frees
        /// small ranges while tens of thousands of histories are live.
        std::map<GuestAddr, SmcRewriteCount> smc_rewrites;
        /// Records published in this shard. Written under the exclusive
        /// lock; read without it by compile_memo_size().
        std::atomic<usize> records{0};
        /// Monotonic successful publications. Release-incremented only after
        /// the full record/index is installed under lock. Never reset by
        /// purge/clear: a late-probe snapshot must not suffer an ABA there.
        std::atomic<u64> publication_sequence{0};
        /// smc_rewrites.size(). Written under the exclusive lock; read
        /// without it so the common "address never rewritten" answer takes
        /// no lock at all.
        std::atomic<usize> smc_tracked{0};
    };
    static constexpr usize kMemoShards = 64;
    static_assert((kMemoShards & (kMemoShards - 1)) == 0);
    static std::array<Shard, kMemoShards>                   s_shards;
    /// Largest (last page - first page) of any record indexed since the last
    /// clear, in pages. A record touching page P starts on a page in
    /// [P - span, P], which bounds the shards a page purge must visit.
    static std::atomic<u64>                                 s_max_span_pages;
    static std::atomic<bool>                                s_compiled_memo_enabled;
    static bool drain_retirement_front_locked(u64 generation,
                                              usize budget) noexcept;

    [[nodiscard]] static usize shard_index(GuestAddr start_addr) noexcept {
        // Fibonacci hash of the page number: neighbouring pages land in
        // different shards.
        const u64 page = static_cast<u64>(start_addr) >> 12;
        return static_cast<usize>((page * 0x9E3779B97F4A7C15ull) >> 58) &
               (kMemoShards - 1);
    }
    static_assert(kMemoShards == 64, "shard_index takes the top 6 bits");
    [[nodiscard]] static Shard& shard_for(GuestAddr start_addr) noexcept {
        return s_shards[shard_index(start_addr)];
    }

    /// Release everything a record derived outside its table entry: its guest
    /// page retains and its page-index membership (only when it was the LAST
    /// translation at its address, since the page index is keyed by start
    /// address). The caller then drops the entry from the table. Caller holds
    /// @p shard's lock exclusively.
    static void release_record_locked(Shard& shard, const CompiledKey& key,
                                      GuestMemory* memory,
                                      bool last_at_addr) noexcept;
    static bool make_room_for_key_locked(Shard& shard,
                                         const CompiledKey& key) noexcept;
    /// Erase the records at @p addr in @p shard for which @p retire returns
    /// true, releasing each through release_record_locked. Caller holds
    /// @p shard's lock exclusively.
    template <typename F>
    static usize erase_records_at_locked(Shard& shard, GuestAddr addr,
                                         F&& retire) noexcept;
    /// Add a freshly inserted record to the page index, and retain its guest
    /// code pages unless the caller already did (@p pages_retained). Caller
    /// holds @p shard's lock exclusively.
    static void index_compiled_record_locked(Shard& shard,
                                             const CompiledKey& key,
                                             const CompiledFacts& record,
                                             bool pages_retained) noexcept;
    /// Retain / release every guest page [key.start_addr, +guest_size)
    /// touches in @p memory's code-page map. No memo lock is needed.
    static void retain_record_pages(const CompiledKey& key,
                                    GuestMemory* memory) noexcept;
    static void release_record_pages(const CompiledKey& key,
                                     GuestMemory* memory) noexcept;
    /// Purge pass of purge_shared_records_overlapping over one shard.
    /// @p verify non-null: a revalidation; keep records whose bytes in
    /// @p verify still hash to the key's code_hash.
    static usize purge_shard_overlapping(Shard& shard, GuestAddr addr,
                                         GuestAddr end, GuestAddr first_page,
                                         GuestAddr last_page,
                                         u64 generation,
                                         GuestMemory* verify = nullptr) noexcept;

public:
    /// Best-effort admission for optional background work. A busy shard or
    /// any published variant lets dispatch handle this address on demand.
    [[nodiscard]] static bool should_speculate_at(GuestAddr address) noexcept {
        Shard& shard = shard_for(address);
        std::shared_lock<JitMemoLock> lock(shard.lock, std::try_to_lock);
        return lock.owns_lock() && !shard.compiled.contains(address);
    }

    /// Whether some thread's dispatcher compiled the code at @p address as a
    /// block of its own that others may link to, in the mode @p is_64bit says,
    /// and that translation is still live.
    [[nodiscard]] static bool has_live_translation(GuestAddr address, bool is_64bit) noexcept;

    /// Enable the process-wide compile memo.  Call once from the main
    /// runtime after JIT init.  Tests should not enable this.
    static void enable_compile_memo() noexcept {
        s_compiled_memo_enabled.store(true, std::memory_order_release);
    }

    static void disable_compile_memo() noexcept {
        s_compiled_memo_enabled.store(false, std::memory_order_release);
    }

    /// Queue revoked generations for bounded physical cleanup. Readers
    /// refuse revoked records immediately using the arena generation guard.
    /// Registered with JitCodeArena as its retirement observer; see the hook's
    /// comment for why the arena calls out rather than reaching in.
    static void queue_retired_generations(
        const std::vector<u64>& generations);
    static void maintain_retirements() noexcept;
    static void clear_compile_memo() noexcept;

    /// Number of records currently published in the shared table.
    [[nodiscard]] static usize compile_memo_size() noexcept;

    /// Shared-table counters. `fresh_emits` is every block that actually ran
    /// the emitter into the arena; `compile_hits` are compile() calls the
    /// memo answered instead; `cold_adoptions` are dispatcher cold-path misses
    /// the table answered before the block was decoded. The sum of the three
    /// is roughly "blocks that became executable somewhere", and the ratio
    /// of fresh_emits to that sum is how much duplicated emission remains.
    struct CompileMemoStats {
        u64 compile_probes{0};
        u64 compile_hits{0};
        u64 fresh_emits{0};
        u64 cold_probes{0};
        u64 cold_adoptions{0};
        u64 cold_hash_mismatches{0};
        u64 cold_demoted{0};
        u64 smc_purges{0};
        usize records{0};
    };
    [[nodiscard]] static CompileMemoStats compile_memo_stats() noexcept;
    /// DIAGNOSTIC: one line per record -- start_addr code_hash guest_size
    /// is_64bit code_size native_insns -- for cross-process overlap studies.
    /// Written at perf-window stop when /tmp/vitreo-jit-memo-dump exists.
    static void dump_records(const char* path) noexcept;
    static void reset_compile_memo_stats() noexcept;

    /// Executable write at [addr, addr+size): erase every shared record whose
    /// guest bytes overlap it and count rewrites toward process-wide demotion. Called
    /// from the writing thread's observer and from every thread's
    /// synchronize_executable_writes(); idempotent, cheap when no record
    /// touches the written pages.
    /// @return number of records erased
    static usize purge_shared_records_overlapping(GuestAddr addr,
                                                  usize size,
                                                  u64 generation = 0,
                                                  GuestMemory* verify = nullptr) noexcept;

    /// FNV-1a over the guest bytes [addr, addr+len): the identity every
    /// compile keys the memo with (JitCompiler::compile_attempt). False when
    /// the range is unreadable or empty.
    [[nodiscard]] static bool hash_guest_bytes(GuestMemory& memory,
                                               GuestAddr addr, u32 len,
                                               u64& hash_out) noexcept;

    /// Revalidation: true when @p block's compiled code is a translation of
    /// the CURRENT guest bytes: a shared record publishes exactly that code
    /// pointer under a key whose byte hash matches the bytes now in memory.
    /// Without such a record (memo off, record evicted or denied admission)
    /// nothing vouches for the block and it is retranslated.
    [[nodiscard]] static bool translation_matches_current_bytes(
        GuestMemory& memory, const BasicBlock& block) noexcept;

    /// Translation churn (kChurnRecompileLimit) counts rewrites of code at
    /// one address. Once that memory is decommitted or released the code it
    /// counted no longer exists, and an allocation reusing the address holds
    /// new code (a guest GC reusing a code-space page): its history starts
    /// over. Registered as GuestMemory's range-released hook.
    static void forget_churn_in_range(GuestMemory* memory, GuestAddr addr,
                                      usize size) noexcept;
    /// Released ranges for per-compiler churn backstops: a sequence that
    /// moves on every release, and the ranges released after @p since.
    /// Returns false when the ring no longer holds all of them (forget all).
    [[nodiscard]] static u64 churn_release_sequence() noexcept;
    struct ReleasedRange { GuestAddr lo; GuestAddr hi; };
    [[nodiscard]] static bool churn_releases_after(
        u64 since, std::vector<ReleasedRange>& out) noexcept;

    /// True when repeated executable writes demoted the block at `addr` to the
    /// interpreter process-wide.
    [[nodiscard]] static bool shared_smc_demoted(GuestAddr addr) noexcept;
    /// Every compile asks this. An address whose shard tracks no rewrite
    /// history is accepted without locking. Other outcomes that leave the
    /// history unchanged (untracked address, already demoted, same byte
    /// identity) are decided under the shard's shared lock; only a
    /// byte-identity change takes it exclusively, and re-reads the history
    /// there.
    [[nodiscard]] static bool accept_smc_compilation(
        GuestAddr addr, u64 code_hash, bool& tracked) noexcept;

    /// Publish the translation @p build fills in, unless an equal key is
    /// already published or the arena chunk holding @p code no longer
    /// carries @p generation. The
    /// record is built before the shard's
    /// exclusive lock is taken; under it every refusal condition is
    /// re-checked, so an insert racing the retirement observer (which
    /// write-locks every shard after the generation moved) either precedes
    /// the purge of its shard (which erases it) or sees the retired
    /// generation, and adopters (who read under the shard's shared lock)
    /// only ever see a complete record.
    /// @return true when the record was inserted
    template <typename Build>
    static bool publish_record(const CompiledKey& key, const void* code,
                               u64 generation, Build&& build) {
        return publish_record_impl(
            key, code, generation,
            [](void* ctx, CompiledRecord& record) {
                (*static_cast<std::remove_reference_t<Build>*>(ctx))(record);
            },
            static_cast<void*>(&build));
    }

    /// The tests' comparison arm (off unless a test forces it) makes
    /// accept_smc_compilation and publish_record take the shard lock
    /// exclusively for the whole lookup/build/insert, with no lock-free or
    /// shared-lock probe first.
    [[nodiscard]] static bool legacy_memo_locking() noexcept;
    /// Tests: 1 legacy; 0 or -1 reader-first (the default).
    static void set_legacy_memo_locking_for_test(int mode) noexcept;

private:
    using BuildRecordFn = void (*)(void* ctx, CompiledRecord& record);
    static bool publish_record_impl(const CompiledKey& key, const void* code,
                                    u64 generation, BuildRecordFn build,
                                    void* ctx);
};

}  // namespace vitreo::cpu::jit
