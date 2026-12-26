// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file jit_compile_memo.cpp
/// @brief Process-wide compiled translation store and invalidation ownership.

#include "jit_compile_memo.hpp"
#include "jit_code_arena.hpp"
#include "jit_block.hpp"

#include <vitreo/hash.hpp>
#include <algorithm>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <shared_mutex>
#include <unordered_set>

namespace vitreo::cpu::jit {

namespace {
struct MemoRetirements {
    std::mutex queue_lock;
    std::deque<u64> generations;
    // Only the elected drainer (or explicit memo clear) touches the cursor.
    // Publishing a retirement never waits for its shard or page releases.
    std::mutex drain_lock;
    usize shard{0};
};
MemoRetirements g_memo_retirements;
// Count examined addresses and shard visits. Releasing one address may
// remove several variations, each retaining one or more guest code pages.
constexpr usize kMemoRetirementWorkPerSafePoint = 256;

struct CompileFlightKey {
    GuestMemory* memory;
    JitCompileMemo::CompiledKey code;
    u64 executable_generation;
    u32 instruction_count;
    bool operator==(const CompileFlightKey&) const = default;
};
struct CompileFlightHash {
    usize operator()(const CompileFlightKey& key) const noexcept {
        usize h = JitCompileMemo::CompiledKeyHash{}(key.code);
        const auto mix = [&](usize value) { h ^= value + (h << 6) + (h >> 2); };
        mix(std::hash<GuestMemory*>{}(key.memory));
        mix(std::hash<u64>{}(key.executable_generation));
        mix(std::hash<u32>{}(key.instruction_count));
        return h;
    }
};
}

struct CompileFlightState {
    explicit CompileFlightState(const CompileFlightKey& identity) : key(identity) {}
    CompileFlightKey key;
    std::condition_variable done;
    bool active{true};
};

namespace {
using CompileFlightMap = std::unordered_map<
    CompileFlightKey, std::shared_ptr<CompileFlightState>, CompileFlightHash>;
struct CompileFlightShard {
    std::mutex mutex;
    CompileFlightMap active;
};
std::array<CompileFlightShard, JitCompileMemo::kMemoShards> g_compile_flights;
std::atomic<usize> g_compile_waiters{0};
// A nested callback may need another compiler while its caller owns a claim.
// Never wait in that situation: two callbacks could otherwise form a cycle.
thread_local usize g_owned_compile_claims = 0;
// One unlinked node per thread. Its state holds only identity and wakeup
// storage, never guest memory/IR/native-code ownership. State reuse also
// requires the same shard mutex: use_count alone is not synchronization
// with the completed waiter's reads of active under its old mutex.
thread_local CompileFlightMap::node_type g_cached_compile_flight;
}

void JitCompileMemo::CompilationClaim::acquire(
    GuestMemory& memory, const CompiledKey& key,
    u32 instruction_count, u64 executable_generation) {
    m_waited = false;
    if (g_owned_compile_claims != 0) return;
    const CompileFlightKey identity{&memory, key, executable_generation, instruction_count};
    auto& shard = g_compile_flights[JitCompileMemo::shard_index(key.start_addr)];
    std::unique_lock lock(shard.mutex);
    if (const auto it = shard.active.find(identity); it != shard.active.end()) {
        auto state = it->second;
        m_waited = true;
        struct Waiting {
            Waiting() { g_compile_waiters.fetch_add(1, std::memory_order_relaxed); }
            ~Waiting() { g_compile_waiters.fetch_sub(1, std::memory_order_relaxed); }
        } waiting;
        state->done.wait(lock, [&] { return !state->active; });
        return;
    }
    if (!g_cached_compile_flight.empty() &&
        JitCompileMemo::shard_index(g_cached_compile_flight.key().code.start_addr) ==
            JitCompileMemo::shard_index(key.start_addr) &&
        g_cached_compile_flight.mapped().use_count() == 1) {
        auto& state = g_cached_compile_flight.mapped();
        state->key = identity;
        state->active = true;
        g_cached_compile_flight.key() = identity;
        auto inserted = shard.active.insert(std::move(g_cached_compile_flight));
        m_state = inserted.position->second;
    } else {
        // Do not reset a state synchronized by another shard's mutex. Drop
        // the cached node; any former waiter keeps its own strong reference.
        g_cached_compile_flight = {};
        auto state = std::make_shared<CompileFlightState>(identity);
        shard.active.emplace(identity, state);
        m_state = std::move(state);
    }
    ++g_owned_compile_claims;
}

JitCompileMemo::CompilationClaim::~CompilationClaim() {
    if (!m_state) return;
    auto& shard = g_compile_flights[JitCompileMemo::shard_index(m_state->key.code.start_addr)];
    CompileFlightMap::node_type completed;
    {
        std::lock_guard lock(shard.mutex);
        completed = shard.active.extract(m_state->key);
        m_state->active = false;
    }
    --g_owned_compile_claims;
    m_state->done.notify_all();
    // Notify before caching. m_state itself remains a reference until this
    // destructor returns, and surviving waiters independently retain theirs.
    g_cached_compile_flight = std::move(completed);
}

usize JitCompileMemo::compile_waiters_for_test() noexcept {
    return g_compile_waiters.load(std::memory_order_relaxed);
}

// Process-wide compiled-block memo (Stage A2).
std::array<JitCompileMemo::Shard, JitCompileMemo::kMemoShards> JitCompileMemo::s_shards;
std::atomic<u64>                                               JitCompileMemo::s_max_span_pages{0};
std::atomic<bool>                                              JitCompileMemo::s_compiled_memo_enabled{false};

namespace {
std::atomic<u64> g_shared_smc_purges{0};

using Shard = JitCompileMemo::Shard;

/// Every shard lock held exclusively, taken in index order (the only order
/// any path takes more than one shard lock in).
struct AllShardsExclusive {
    AllShardsExclusive() noexcept {
        for (Shard& shard : JitCompileMemo::s_shards) shard.lock.lock();
    }
    ~AllShardsExclusive() {
        for (usize i = JitCompileMemo::kMemoShards; i-- > 0;) {
            JitCompileMemo::s_shards[i].lock.unlock();
        }
    }
    AllShardsExclusive(const AllShardsExclusive&) = delete;
    AllShardsExclusive& operator=(const AllShardsExclusive&) = delete;
};

void note_span_pages(u64 span) noexcept {
    u64 seen = JitCompileMemo::s_max_span_pages.load(std::memory_order_relaxed);
    while (span > seen &&
           !JitCompileMemo::s_max_span_pages.compare_exchange_weak(
               seen, span, std::memory_order_seq_cst,
               std::memory_order_relaxed)) {
    }
}
}  // namespace

u64 shared_table_smc_purges() noexcept {
    return g_shared_smc_purges.load(std::memory_order_relaxed);
}
void reset_shared_table_smc_purges() noexcept {
    g_shared_smc_purges.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Shared compiled-block table maintenance.
//
// JitCompileMemo::s_shards hold the process-wide table of every published
// translation, keyed by guest start address and sharded by start page; the
// per-thread BlockCache is an L1 over it. Everything here runs under the
// owning shard's lock held exclusively, and every removal goes through
// release_record_locked so the shard's page index, the page retains and the
// retained-IR budget can never disagree with its primary map.
// ---------------------------------------------------------------------------

void JitCompileMemo::retain_record_pages(const CompiledKey& key,
                                         GuestMemory* memory) noexcept {
    if (memory == nullptr || key.guest_size == 0) return;
    memory->retain_jit_code_range(key.start_addr, key.start_addr + key.guest_size);
}

void JitCompileMemo::release_record_pages(const CompiledKey& key,
                                          GuestMemory* memory) noexcept {
    if (memory == nullptr || key.guest_size == 0) return;
    memory->release_jit_code_range(key.start_addr, key.start_addr + key.guest_size);
}

void JitCompileMemo::index_compiled_record_locked(Shard& shard,
                                                  const JitCompileMemo::CompiledKey& key,
                                                  JitCompileMemo::CompiledRecord& record,
                                                  bool pages_retained) noexcept {
    static std::once_flag teardown_hook_once;
    std::call_once(teardown_hook_once, [] {
        GuestMemory::set_teardown_hook(&JitCompileMemo::forget_guest_memory);
        GuestMemory::set_range_released_hook(
            &JitCompileMemo::forget_churn_in_range);
    });
    shard.records.store(shard.records.load(std::memory_order_relaxed) + 1,
                        std::memory_order_relaxed);
    if (record.arena_generation != kImageCodeGeneration) {
        shard.arena_publications[record.arena_generation].push_back(
            key.start_addr);
    }
    if (key.guest_size == 0) return;
    const GuestAddr last = key.start_addr + key.guest_size - 1;
    const GuestAddr first_page = key.start_addr & ~GuestAddr{0xFFF};
    const GuestAddr last_page = last & ~GuestAddr{0xFFF};
    note_span_pages((last_page - first_page) >> 12);
    for (GuestAddr page = first_page;; page += 0x1000) {
        auto& starts = shard.pages[page];
        const auto from_page = static_cast<i32>(static_cast<i64>(key.start_addr - page));
        const auto known = std::find_if(starts.begin(), starts.end(), [&](const PageStart& s) {
            return s.from_page == from_page;
        });
        if (known == starts.end()) {
            starts.push_back({from_page, key.guest_size});
        } else {
            known->bytes = std::max(known->bytes, u32{key.guest_size});
        }
        // The record, not any thread's cache entry, owns the page's "holds
        // compiled code" mark: a thread that compiled the block may evict it
        // or exit while the translation stays adoptable by everyone else.
        if (record.memory && !pages_retained) {
            (void)record.memory->retain_jit_code_page(
                page, GuestMemory::jit_code_line_mask(page, key.start_addr, last + 1));
        }
        if (page == last_page) break;
    }
}

void JitCompileMemo::release_record_locked(Shard& shard, const CompiledKey& key,
                                           CompiledRecord& record,
                                           bool last_at_addr) noexcept {
    if (key.guest_size != 0) {
        const GuestAddr last = key.start_addr + key.guest_size - 1;
        for (GuestAddr page = key.start_addr & ~GuestAddr{0xFFF};;
             page += 0x1000) {
            if (last_at_addr) {
                if (auto pit = shard.pages.find(page); pit != shard.pages.end()) {
                    auto& starts = pit->second;
                    std::erase_if(starts, [&](const PageStart& s) {
                        return s.start(page) == key.start_addr;
                    });
                    if (starts.empty()) shard.pages.erase(pit);
                }
            }
            if (record.memory) record.memory->release_jit_code_page(page);
            if (page == (last & ~GuestAddr{0xFFF})) break;
        }
    }
    if (record.ir_bytes != 0) memo_ir_release(record.ir_bytes);
    if (const usize n = shard.records.load(std::memory_order_relaxed); n != 0) {
        shard.records.store(n - 1, std::memory_order_relaxed);
    }
}

template <typename F>
void JitCompileMemo::erase_records_locked(Shard& shard, F&& retire) noexcept {
    for (auto it = shard.compiled.begin(); it != shard.compiled.end();) {
        CompiledList& list = it->second;
        // Decide first, then release: whether a record is the last at its
        // address depends on how many of its siblings survive.
        usize surviving = list.size();
        list.for_each([&](CompiledEntry& e) {
            if (retire(e)) --surviving;
        });
        if (surviving == list.size()) {
            ++it;
            continue;
        }
        list.erase_if([&](CompiledEntry& e) {
            if (!retire(e)) return false;
            release_record_locked(shard, e.key, e.record, surviving == 0);
            return true;
        });
        if (list.empty()) {
            it = shard.compiled.erase(it);
        } else {
            ++it;
        }
    }
}

void JitCompileMemo::queue_retired_generations(
    const std::vector<u64>& generations) {
    // A queued generation holds a credit charged by the arena before
    // revocation, bounding the queue even if physical chunks are reused.
    std::lock_guard lock(g_memo_retirements.queue_lock);
    auto& queue = g_memo_retirements.generations;
    queue.insert(queue.end(), generations.begin(), generations.end());
}

void JitCompileMemo::maintain_retirements() noexcept {
    std::unique_lock drain(g_memo_retirements.drain_lock, std::try_to_lock);
    if (!drain) return;
    u64 generation = 0;
    {
        std::lock_guard lock(g_memo_retirements.queue_lock);
        if (g_memo_retirements.generations.empty()) return;
        generation = g_memo_retirements.generations.front();
    }
    if (!drain_retirement_front_locked(generation, kMemoRetirementWorkPerSafePoint)) return;
    {
        std::lock_guard lock(g_memo_retirements.queue_lock);
        g_memo_retirements.generations.pop_front();
    }
    JitCodeArena::complete_memo_retirements(1);
}

bool JitCompileMemo::drain_retirement_front_locked(u64 generation,
                                                   usize budget) noexcept {
    // A publisher racing revocation either indexed its record before this
    // shard is locked or sees the revoked generation and refuses to publish.
    while (budget != 0 && g_memo_retirements.shard < s_shards.size()) {
        Shard& shard = s_shards[g_memo_retirements.shard];
        std::unique_lock<JitMemoLock> memo_lock(shard.lock, std::try_to_lock);
        if (!memo_lock) return false;
        --budget;
        const auto published = shard.arena_publications.find(generation);
        if (published != shard.arena_publications.end()) {
            auto& addresses = published->second;
            while (budget != 0 && !addresses.empty()) {
                --budget;
                const GuestAddr addr = addresses.back();
                addresses.pop_back();
                const auto record = shard.compiled.find(addr);
                if (record == shard.compiled.end()) continue;
                CompiledList& list = record->second;
                usize surviving = list.size();
                list.for_each([&](const CompiledEntry& entry) {
                    if (entry.record.arena_generation == generation) --surviving;
                });
                if (surviving == list.size()) continue;
                list.erase_if([&](CompiledEntry& entry) {
                    if (entry.record.arena_generation != generation) return false;
                    JitCodeArena::note_retired_translation(entry.key.start_addr,
                                                           entry.key.code_hash);
                    release_record_locked(shard, entry.key, entry.record,
                                          surviving == 0);
                    return true;
                });
                if (list.empty()) shard.compiled.erase(record);
            }
            if (!addresses.empty()) return false;
            shard.arena_publications.erase(published);
        }
        ++g_memo_retirements.shard;
    }
    if (g_memo_retirements.shard != s_shards.size()) return false;
    g_memo_retirements.shard = 0;
    return true;
}

void JitCompileMemo::clear_compile_memo() noexcept {
    std::lock_guard drain(g_memo_retirements.drain_lock);
    AllShardsExclusive all;
    for (Shard& shard : s_shards) {
        erase_records_locked(shard, [](const CompiledEntry&) { return true; });
        shard.compiled.clear();
        shard.arena_publications.clear();
        shard.pages.clear();
        shard.smc_rewrites.clear();
        shard.records.store(0, std::memory_order_relaxed);
        shard.smc_tracked.store(0, std::memory_order_release);
    }
    s_max_span_pages.store(0, std::memory_order_seq_cst);
    g_memo_retirements.shard = 0;
    usize discarded = 0;
    {
        std::lock_guard lock(g_memo_retirements.queue_lock);
        discarded = g_memo_retirements.generations.size();
        g_memo_retirements.generations.clear();
    }
    JitCodeArena::complete_memo_retirements(discarded);
    // Every record is gone, so the retained-IR budget is fully released even
    // if some record's accounting drifted.
    memo_ir_reset();
}

usize JitCompileMemo::compile_memo_size() noexcept {
    usize total = 0;
    for (const Shard& shard : s_shards) {
        total += shard.records.load(std::memory_order_relaxed);
    }
    return total;
}

void JitCompileMemo::forget_guest_memory(GuestMemory* memory) noexcept {
    if (memory == nullptr) return;
    forget_inline_cont_sites(memory);
    AllShardsExclusive all;
    // The normal case is process exit, where the dying address space owns
    // every record. Drop the tables wholesale then. Erasing record by record
    // costs O(blocks on the page) per record in the page index, which is
    // quadratic: a launcher killed with SIGTERM spent minutes here
    // (sampled inside std::remove in the per-record erase). The result is
    // the same as the loop below. The page table only ever holds entries
    // for indexed records, the pages are unmapped with the address space so
    // there is nothing to release into, and the IR budget is returned in one
    // step.
    usize owned_ir_bytes = 0;
    bool owns_every_record = true;
    for (const Shard& shard : s_shards) {
        for (const auto& [addr, list] : shard.compiled) {
            (void)addr;
            list.for_each([&](const CompiledEntry& e) {
                if (e.record.memory != memory) owns_every_record = false;
                owned_ir_bytes += e.record.ir_bytes;
            });
            if (!owns_every_record) break;
        }
        if (!owns_every_record) break;
    }
    if (owns_every_record) {
        if (owned_ir_bytes != 0) memo_ir_release(owned_ir_bytes);
        for (Shard& shard : s_shards) {
            shard.compiled.clear();
            shard.arena_publications.clear();
            shard.pages.clear();
            shard.records.store(0, std::memory_order_relaxed);
        }
        return;
    }
    for (Shard& shard : s_shards) {
        erase_records_locked(shard, [&](CompiledEntry& e) {
            if (e.record.memory != memory) return false;
            // The pages are being unmapped with the address space; there is
            // nothing to release into.
            e.record.memory = nullptr;
            return true;
        });
    }
}

bool JitCompileMemo::shared_smc_demoted(GuestAddr addr) noexcept {
    if (!JitCompileMemo::s_compiled_memo_enabled.load(std::memory_order_acquire)) return false;
    Shard& shard = shard_for(addr);
    if (shard.smc_tracked.load(std::memory_order_acquire) == 0) return false;
    std::shared_lock<JitMemoLock> lock(shard.lock);
    const auto it = shard.smc_rewrites.find(addr);
    return it != shard.smc_rewrites.end() && it->second.count >= JitCompileMemo::kChurnRecompileLimit;
}

namespace {
std::atomic<bool> g_legacy_memo_lock{false};
}  // namespace

bool JitCompileMemo::legacy_memo_locking() noexcept {
    return g_legacy_memo_lock.load(std::memory_order_relaxed);
}

void JitCompileMemo::set_legacy_memo_locking_for_test(int mode) noexcept {
    g_legacy_memo_lock.store(mode > 0, std::memory_order_relaxed);
}

bool JitCompileMemo::accept_smc_compilation(
    GuestAddr addr, u64 code_hash, bool& tracked) noexcept {
    Shard& shard = shard_for(addr);
    if (!legacy_memo_locking()) {
        // A history is only ever created by a purge, under the exclusive
        // lock; with none in this shard the address is untracked, which is
        // what the locked lookup would have answered at this instant.
        if (shard.smc_tracked.load(std::memory_order_acquire) == 0) {
            tracked = false;
            return true;
        }
        std::shared_lock<JitMemoLock> rlock(shard.lock);
        const auto it = shard.smc_rewrites.find(addr);
        tracked = it != shard.smc_rewrites.end();
        if (!tracked) return true;
        const SmcRewriteCount& history = it->second;
        if (history.count >= kChurnRecompileLimit) return false;
        if (history.have_code_hash && history.last_code_hash == code_hash) {
            return true;
        }
    }
    std::unique_lock<JitMemoLock> lock(shard.lock);
    const auto it = shard.smc_rewrites.find(addr);
    tracked = it != shard.smc_rewrites.end();
    if (!tracked) return true;
    auto& history = it->second;
    if (history.count >= kChurnRecompileLimit) return false;
    if (history.have_code_hash && history.last_code_hash != code_hash) {
        if (++history.count == kChurnRecompileLimit) smc_note_demote();
    }
    history.last_code_hash = code_hash;
    history.have_code_hash = true;
    return history.count < kChurnRecompileLimit;
}

bool JitCompileMemo::make_room_for_key_locked(Shard& shard, CompiledList& list,
                                               const CompiledKey& key) noexcept {
    const CompiledEntry* existing = list.find(key);
    if (existing == nullptr) return true;
    if (JitCodeArena::arena_code_live(existing->record.code,
                                     existing->record.arena_generation)) return false;
    const bool last_at_addr = list.size() == 1;
    list.erase_if([&](CompiledEntry& entry) {
        if (!(entry.key == key)) return false;
        release_record_locked(shard, entry.key, entry.record, last_at_addr);
        return true;
    });
    return true;
}

bool JitCompileMemo::publish_record_impl(const CompiledKey& key,
                                         const void* code, u64 generation,
                                         usize ir_bytes, BuildRecordFn build,
                                         void* ctx) {
    Shard& shard = shard_for(key.start_addr);
    if (legacy_memo_locking()) {
        std::unique_lock<JitMemoLock> wlock(shard.lock);
        CompiledList& list = shard.compiled[key.start_addr];
        if (JitCodeArena::arena_code_live(code, generation) &&
            make_room_for_key_locked(shard, list, key) &&
            (ir_bytes == 0 || memo_ir_admit(ir_bytes))) {
            CompiledRecord record{};
            build(ctx, record);
            CompiledEntry& stored = list.push(key, std::move(record));
            index_compiled_record_locked(shard, key, stored.record,
                                         /*pages_retained=*/false);
            shard.publication_sequence.store(
                shard.publication_sequence.load(std::memory_order_relaxed) + 1,
                std::memory_order_release);
            return true;
        }
        // The probe above created the node; do not leave an empty list
        // behind for the cold-path probe to find.
        if (list.empty()) shard.compiled.erase(key.start_addr);
        return false;
    }

    bool have_list = false;
    {
        std::shared_lock<JitMemoLock> rlock(shard.lock);
        if (!JitCodeArena::arena_code_live(code, generation)) return false;
        if (const auto lit = shard.compiled.find(key.start_addr);
            lit != shard.compiled.end()) {
            const CompiledEntry* existing = lit->second.find(key);
            if (existing != nullptr &&
                JitCodeArena::arena_code_live(existing->record.code,
                                             existing->record.arena_generation)) return false;
            have_list = true;
        }
    }

    // Declared before the lock so a refused record and an unused node are
    // freed after it is released.
    CompiledRecord record{};
    build(ctx, record);
    decltype(Shard::compiled)::node_type node;
    if (!have_list) {
        decltype(Shard::compiled) scratch;
        scratch.try_emplace(key.start_addr);
        node = scratch.extract(scratch.begin());
    }

    // Mark the record's guest pages as holding code before taking the write
    // lock, so the code-page shards (and any JIT-view mprotect a first retain
    // performs) are never entered while this memo shard is write-held.
    //
    // Ordering: retain_jit_code_page() has fully published each page's mark
    // (span, map byte, check bit, JIT-view protection) when it returns, and
    // the record only becomes reachable by the insert below, under the write
    // lock that every adopter acquires. So, as before, no thread can reach
    // this translation while a store into its bytes could bypass the SMC
    // helper. Marking early only over-reports for the window up to the insert
    // (a store merely takes the checked helper); a refused insert drops
    // exactly the references taken here, so every page's count still equals
    // the number of live records (and cache entries) that retained it.
    GuestMemory* const memory = record.memory;
    retain_record_pages(key, memory);
    bool inserted = false;
    {
        std::unique_lock<JitMemoLock> wlock(shard.lock);
        // The retirement observer write-locks this shard after the
        // chunk's generation moved: checked here, the insert either precedes
        // that purge (which erases it) or observes the retirement.
        auto lit = shard.compiled.find(key.start_addr);
        if (JitCodeArena::arena_code_live(code, generation) &&
            (lit == shard.compiled.end() ||
             make_room_for_key_locked(shard, lit->second, key)) &&
            (ir_bytes == 0 || memo_ir_admit(ir_bytes))) {
            if (lit == shard.compiled.end()) {
                lit = node.empty()
                          ? shard.compiled.try_emplace(key.start_addr).first
                          : shard.compiled.insert(std::move(node)).position;
            }
            CompiledEntry& stored = lit->second.push(key, std::move(record));
            index_compiled_record_locked(shard, key, stored.record,
                                         /*pages_retained=*/true);
            shard.publication_sequence.store(
                shard.publication_sequence.load(std::memory_order_relaxed) + 1,
                std::memory_order_release);
            inserted = true;
        } else if (lit != shard.compiled.end() && lit->second.empty()) {
            shard.compiled.erase(lit);
        }
    }
    // The compiling thread's GuestMemory outlives its compile, so the pages
    // can be released after the lock.
    if (!inserted) release_record_pages(key, memory);
    return inserted;
}

usize JitCompileMemo::purge_shard_overlapping(Shard& shard, GuestAddr addr,
                                              GuestAddr end,
                                              GuestAddr first_page,
                                              GuestAddr last_page,
                                              u64 generation,
                                              GuestMemory* verify) noexcept {
    // Shared probe first: executable writes to data on RWX pages are the
    // common case and must not serialise every thread on the write lock.
    struct Victim {
        CompiledKey key;
        u64 arena_generation;
    };
    std::vector<Victim> victims;
    {
        std::shared_lock<JitMemoLock> rlock(shard.lock);
        if (shard.pages.empty()) return 0;
        auto collect = [&](GuestAddr page, const std::vector<PageStart>& starts) {
            for (const PageStart& s : starts) {
                const GuestAddr start = s.start(page);
                if (start >= end || start + s.bytes <= addr) continue;
                auto lit = shard.compiled.find(start);
                if (lit == shard.compiled.end()) continue;
                lit->second.for_each([&](const CompiledEntry& e) {
                    const GuestAddr key_end = e.key.start_addr + e.key.guest_size;
                    if (e.key.start_addr < end && key_end > addr) {
                        if (!JitCodeArena::arena_code_live(e.record.code,
                                                          e.record.arena_generation)) return;
                        u64 current = 0;
                        if (verify != nullptr && e.record.memory == verify &&
                            hash_guest_bytes(*verify, e.key.start_addr,
                                             e.key.guest_size, current) &&
                            current == e.key.code_hash) {
                            return;  // still translates the bytes in memory
                        }
                        victims.push_back(Victim{e.key, e.record.arena_generation});
                    }
                });
            }
        };
        const u64 range_pages = ((last_page - first_page) >> 12) + 1;
        if (range_pages > shard.pages.size()) {
            // A large write over a sparse shard: walk the shard's pages.
            for (const auto& [page, starts] : shard.pages) {
                if (page >= first_page && page <= last_page) collect(page, starts);
            }
        } else {
            for (GuestAddr page = first_page;; page += 0x1000) {
                if (auto pit = shard.pages.find(page); pit != shard.pages.end()) {
                    collect(page, pit->second);
                }
                if (page == last_page) break;
            }
        }
    }
    if (victims.empty()) return 0;
    usize erased = 0;
    std::unique_lock<JitMemoLock> wlock(shard.lock);
    for (const Victim& victim : victims) {
        const CompiledKey& key = victim.key;
        auto lit = shard.compiled.find(key.start_addr);
        if (lit == shard.compiled.end()) continue;
        CompiledList& list = lit->second;
        const CompiledEntry* existing = list.find(key);
        if (existing == nullptr ||
            existing->record.arena_generation != victim.arena_generation ||
            !JitCodeArena::arena_code_live(existing->record.code,
                                          victim.arena_generation)) continue;
        auto [hit, inserted] = shard.smc_rewrites.try_emplace(key.start_addr);
        if (inserted) {
            shard.smc_tracked.store(shard.smc_tracked.load(std::memory_order_relaxed) + 1,
                                    std::memory_order_release);
        }
        auto& history = hit->second;
        if (!history.have_code_hash) {
            history.last_code_hash = key.code_hash;
            history.have_code_hash = true;
        }
        history.last_generation = std::max(history.last_generation, generation);
        const bool last_at_addr = list.size() == 1;
        list.erase_if([&](CompiledEntry& e) {
            if (!(e.key == key)) return false;
            release_record_locked(shard, e.key, e.record, last_at_addr);
            return true;
        });
        if (list.empty()) shard.compiled.erase(lit);
        ++erased;
    }
    return erased;
}

usize JitCompileMemo::purge_shared_records_overlapping(GuestAddr addr,
                                                     usize size,
                                                     u64 generation,
                                                     GuestMemory* verify) noexcept {
    if (size == 0) return 0;
    const GuestAddr end = addr + size;
    const GuestAddr first_page = addr & ~GuestAddr{0xFFF};
    const GuestAddr last_page = (end - 1) & ~GuestAddr{0xFFF};
    // A record touching the written pages starts at most s_max_span_pages
    // before the first of them, and records live in their start page's
    // shard: visit exactly the shards of those start pages.
    const u64 span = s_max_span_pages.load(std::memory_order_seq_cst);
    const GuestAddr reach = static_cast<GuestAddr>(span) << 12;
    const GuestAddr lowest_start = first_page > reach ? first_page - reach : 0;
    u64 shard_mask = 0;
    if (((last_page - lowest_start) >> 12) + 1 >= kMemoShards) {
        shard_mask = ~u64{0};
    } else {
        for (GuestAddr page = lowest_start;; page += 0x1000) {
            shard_mask |= u64{1} << shard_index(page);
            if (page == last_page) break;
        }
    }
    usize erased = 0;
    for (usize i = 0; i < kMemoShards; ++i) {
        if ((shard_mask & (u64{1} << i)) == 0) continue;
        erased += purge_shard_overlapping(s_shards[i], addr, end, first_page,
                                          last_page, generation, verify);
    }
    if (erased != 0) {
        g_shared_smc_purges.fetch_add(erased, std::memory_order_relaxed);
    }
    return erased;
}

bool JitCompileMemo::hash_guest_bytes(GuestMemory& memory, GuestAddr addr,
                                      u32 len, u64& hash_out) noexcept {
    if (len == 0) return false;
    if (const Byte* mapped = memory.host_ptr(addr, len)) {
        hash_out = fnv1a64_bytes(mapped, len);
        return true;
    }
    u8 chunk[64];
    u64 hash = kFnv1a64OffsetBasis;
    usize remaining = len;
    GuestAddr cursor = addr;
    while (remaining != 0) {
        const usize n = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
        if (memory.read_bytes(cursor, chunk, n).is_err()) return false;
        hash = fnv1a64_bytes(chunk, n, hash);
        cursor += static_cast<GuestAddr>(n);
        remaining -= n;
    }
    hash_out = hash;
    return true;
}

bool JitCompileMemo::translation_matches_current_bytes(
    GuestMemory& memory, const BasicBlock& block) noexcept {
    if (!s_compiled_memo_enabled.load(std::memory_order_acquire)) return false;
    if (block.byte_length == 0 ||
        !JitCodeArena::arena_code_live(block.compiled_code,
                                      block.compiled_arena_generation)) return false;
    u64 hash = 0;
    if (!hash_guest_bytes(memory, block.start_addr, block.byte_length, hash)) {
        return false;
    }
    Shard& shard = shard_for(block.start_addr);
    std::shared_lock<JitMemoLock> rlock(shard.lock);
    const auto it = shard.compiled.find(block.start_addr);
    if (it == shard.compiled.end()) return false;
    bool found = false;
    it->second.for_each([&](const CompiledEntry& e) {
        if (!found && e.record.code == block.compiled_code &&
            e.record.arena_generation == block.compiled_arena_generation &&
            e.record.memory == &memory && e.key.code_hash == hash &&
            e.key.guest_size == block.byte_length &&
            e.key.is_64bit == block.is_64bit) {
            found = true;
        }
    });
    return found;
}

namespace {
constexpr u64 kReleaseRing = 256;
std::mutex g_release_mu;
std::atomic<u64> g_release_seq{0};
struct ReleaseSlot { u64 seq; GuestAddr lo; GuestAddr hi; };
ReleaseSlot g_release_ring[kReleaseRing]{};
}  // namespace

u64 JitCompileMemo::churn_release_sequence() noexcept {
    return g_release_seq.load(std::memory_order_acquire);
}

bool JitCompileMemo::churn_releases_after(
    u64 since, std::vector<ReleasedRange>& out) noexcept {
    std::lock_guard<std::mutex> lock(g_release_mu);
    const u64 now = g_release_seq.load(std::memory_order_relaxed);
    if (now < since || now - since > kReleaseRing) return false;
    for (u64 seq = since + 1; seq <= now; ++seq) {
        const ReleaseSlot& slot = g_release_ring[seq & (kReleaseRing - 1)];
        if (slot.seq != seq) return false;
        out.push_back(ReleasedRange{slot.lo, slot.hi});
    }
    return true;
}

void JitCompileMemo::forget_churn_in_range(GuestMemory* memory,
                                           GuestAddr addr,
                                           usize size) noexcept {
    (void)memory;
    if (size == 0) return;
    const GuestAddr lo = addr;
    const GuestAddr hi = addr + size < addr ? ~GuestAddr{0} : addr + size;
    // Shared histories: only shards that a page of the range maps to and that
    // track any rewrite are touched. The guest often frees a few pages while
    // holding a lock of its own, so this must not scale with the histories
    // of unrelated memory.
    const GuestAddr first_page = lo >> 12;
    const GuestAddr last_page = (hi - 1) >> 12;
    u64 shard_mask = ~u64{0};
    if (last_page - first_page < kMemoShards) {
        shard_mask = 0;
        for (GuestAddr page = first_page; page <= last_page; ++page) {
            shard_mask |= u64{1} << shard_index(page << 12);
        }
    }
    for (usize i = 0; i < kMemoShards; ++i) {
        if ((shard_mask & (u64{1} << i)) == 0) continue;
        Shard& shard = s_shards[i];
        if (shard.smc_tracked.load(std::memory_order_acquire) == 0) continue;
        std::unique_lock<JitMemoLock> wlock(shard.lock);
        const usize before = shard.smc_rewrites.size();
        shard.smc_rewrites.erase(shard.smc_rewrites.lower_bound(lo),
                                 shard.smc_rewrites.lower_bound(hi));
        const usize erased = before - shard.smc_rewrites.size();
        if (erased != 0) {
            shard.smc_tracked.store(
                shard.smc_tracked.load(std::memory_order_relaxed) - erased,
                std::memory_order_release);
        }
    }
    // Per-compiler backstops (m_recompile_counts / m_churn_interpret) drain
    // this ring before their next churn decision.
    std::lock_guard<std::mutex> lock(g_release_mu);
    const u64 seq = g_release_seq.load(std::memory_order_relaxed) + 1;
    g_release_ring[seq & (kReleaseRing - 1)] = ReleaseSlot{seq, lo, hi};
    g_release_seq.store(seq, std::memory_order_release);
}

void JitCompileMemo::dump_records(const char* path) noexcept {
    FILE* f = std::fopen(path, "w");
    if (f == nullptr) return;
    for (Shard& shard : s_shards) {
        std::shared_lock<JitMemoLock> rlock(shard.lock);
        for (const auto& [addr, list] : shard.compiled) {
            (void)addr;
            list.for_each([&](const CompiledEntry& e) {
                std::fprintf(f, "%llx %llx %u %d %u %u\n",
                             static_cast<unsigned long long>(e.key.start_addr),
                             static_cast<unsigned long long>(e.key.code_hash),
                             e.key.guest_size, e.key.is_64bit ? 1 : 0,
                             e.record.code_size, e.record.native_insns);
            });
        }
    }
    std::fclose(f);
}

} // namespace vitreo::cpu::jit
