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

// Process-wide compiled-block memo.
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

// ---- CompiledTable ---------------------------------------------------------

void JitCompileMemo::CompiledTable::unpack(u32 number,
                                           CompiledEntry& out) const noexcept {
    const PackedRecord& from = record(number);
    const Common& common = m_common[from.common];
    out.key = common.key;
    out.number = number;
    out.key.start_addr = from.start_addr;
    out.key.code_hash = from.code_hash;
    out.key.guest_size = from.guest_size;
    out.record.code = from.code;
    out.record.memory = common.memory;
    out.record.arena_generation = from.arena_generation;
    out.record.code_size = from.code_size;
    out.record.native_insns = from.native_insns;
    out.record.link_code_offset = from.link_code_offset;
    out.record.call_code_offset = from.call_code_offset;
    out.record.instruction_count = from.instruction_count;
    out.record.terminal_opcode = from.terminal_opcode;
    out.record.requires_protection_lease = from.requires_protection_lease != 0;
    out.record.ends_with_branch = from.ends_with_branch != 0;
    out.record.cold_offset = from.cold_offset;
    out.record.cold_size = from.cold_size;
    out.record.has_delegate = from.has_delegate != 0;
}

i32 JitCompileMemo::CompiledTable::common_number(const CompiledKey& key,
                                                 GuestMemory* memory) {
    const Common common{policy_of(key), memory};
    const auto known = std::find(m_common.begin(), m_common.end(), common);
    const auto number = static_cast<i32>(known - m_common.begin());
    if (known == m_common.end()) {
        if (m_common.size() > std::numeric_limits<u16>::max()) return -1;
        m_common.push_back(common);
    }
    return number;
}

bool JitCompileMemo::CompiledTable::pack_links(
    PackedRecord& into, const std::vector<DirectLinkMeta>& links) {
    const auto fits = [&](const DirectLinkMeta& link) {
        const auto far = static_cast<i64>(link.target - into.start_addr);
        return static_cast<i32>(far) == far && link.patch_offset % 4 == 0 &&
               link.gen_offset % 4 == 0 && link.patch_offset / 4 <= 0xFFFF &&
               link.gen_offset / 4 <= 0xFFFF;
    };
    if (links.size() <= kLinksInside && std::all_of(links.begin(), links.end(), fits)) {
        into.link_count = static_cast<u8>(links.size());
        for (usize i = 0; i < links.size(); ++i) {
            into.links[i] = {static_cast<i32>(links[i].target - into.start_addr),
                             static_cast<u16>(links[i].patch_offset / 4),
                             static_cast<u16>(links[i].gen_offset / 4)};
        }
        return true;
    }
    into.link_count = kLinksOutside;
    into.first_link_node = 0;
    u32 last = 0;
    for (usize at = 0; at < links.size();) {
        const u32 number = m_nodes.take();
        if (number == 0) {
            free_links(into);
            return false;
        }
        const usize n = std::min(links.size() - at, std::size(LinkNode{}.links));
        LinkNode node{0, static_cast<u32>(n), {}};
        std::copy_n(links.begin() + static_cast<std::ptrdiff_t>(at), n, node.links);
        new (m_nodes.storage(number)) Node{.links = node};
        (last == 0 ? into.first_link_node : m_nodes.at(last).links.next) = number;
        last = number;
        at += n;
    }
    return true;
}

void JitCompileMemo::CompiledTable::free_links(const PackedRecord& of) noexcept {
    if (of.link_count != kLinksOutside) return;
    for (u32 at = of.first_link_node; at != 0;) {
        const u32 next = m_nodes.at(at).links.next;
        m_nodes.give_back(at);
        at = next;
    }
}

void JitCompileMemo::CompiledTable::copy_links(
    const CompiledEntry& entry, std::vector<DirectLinkMeta>& out) const {
    out.clear();
    const PackedRecord& from = record(entry.number);
    if (from.link_count != kLinksOutside) {
        for (u32 i = 0; i < from.link_count; ++i) {
            const PackedLink& link = from.links[i];
            out.push_back({link.patch_words * 4u, link.gen_words * 4u,
                           from.start_addr + static_cast<GuestAddr>(i64{link.target})});
        }
        return;
    }
    for (u32 at = from.first_link_node; at != 0; at = m_nodes.at(at).links.next) {
        const LinkNode& node = m_nodes.at(at).links;
        out.insert(out.end(), node.links, node.links + node.count);
    }
}

bool JitCompileMemo::CompiledTable::add(const CompiledKey& key,
                                        const CompiledRecord& added) {
    const i32 common = common_number(key, added.memory);
    if (common < 0) return false;
    const u32 number = m_nodes.take();
    if (number == 0) return false;
    PackedRecord packed{};
    packed.start_addr = key.start_addr;
    packed.code_hash = key.code_hash;
    packed.code = added.code;
    packed.arena_generation = added.arena_generation;
    packed.guest_size = key.guest_size;
    packed.code_size = added.code_size;
    packed.native_insns = added.native_insns;
    packed.link_code_offset = added.link_code_offset;
    packed.call_code_offset = added.call_code_offset;
    packed.instruction_count = added.instruction_count;
    packed.common = static_cast<u16>(common);
    packed.terminal_opcode = added.terminal_opcode;
    packed.cold_offset = added.cold_offset;
    packed.cold_size = added.cold_size;
    packed.requires_protection_lease = added.requires_protection_lease;
    packed.ends_with_branch = added.ends_with_branch;
    packed.has_delegate = added.has_delegate;
    if (!pack_links(packed, added.links)) {
        m_nodes.give_back(number);
        return false;
    }
    new (m_nodes.storage(number)) Node{.record = packed};
    u32 last = first(key.start_addr);
    if (last == 0) {
        m_index.add(key.start_addr, number, AddressOf{m_nodes});
        return true;
    }
    while (record(last).next != 0) last = record(last).next;
    record(last).next = number;
    return true;
}

void JitCompileMemo::CompiledTable::unchain(GuestAddr addr, u32 previous,
                                            u32 number) noexcept {
    const u32 next = record(number).next;
    if (previous != 0) {
        record(previous).next = next;
    } else if (next != 0) {
        m_index.replace(addr, number, next);
    } else {
        m_index.remove(addr, number, AddressOf{m_nodes});
    }
    free_links(record(number));
    m_nodes.give_back(number);
    if (m_index.size() == 0) m_common.clear();
}

void JitCompileMemo::CompiledTable::clear() noexcept {
    m_index.clear();
    m_nodes.clear();
    m_common.clear();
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
                                                  const JitCompileMemo::CompiledFacts& record,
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
                                           GuestMemory* memory,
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
            if (memory) memory->release_jit_code_page(page);
            if (page == (last & ~GuestAddr{0xFFF})) break;
        }
    }
    if (const usize n = shard.records.load(std::memory_order_relaxed); n != 0) {
        shard.records.store(n - 1, std::memory_order_relaxed);
    }
}

template <typename F>
usize JitCompileMemo::erase_records_at_locked(Shard& shard, GuestAddr addr,
                                              F&& retire) noexcept {
    // Decide first, then release: whether a record is the last at its
    // address depends on how many of its siblings survive.
    usize surviving = 0;
    usize erased = 0;
    shard.compiled.for_each_at(addr, [&](const CompiledEntry& e) {
        ++(retire(e) ? erased : surviving);
    });
    if (erased == 0) return 0;
    shard.compiled.erase_if(addr, [&](const CompiledEntry& e) {
        if (!retire(e)) return false;
        release_record_locked(shard, e.key, e.record.memory, surviving == 0);
        return true;
    });
    return erased;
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
                const auto retired = [&](const CompiledEntry& entry) {
                    return entry.record.arena_generation == generation;
                };
                shard.compiled.for_each_at(addr, [&](const CompiledEntry& entry) {
                    if (!retired(entry)) return;
                    JitCodeArena::note_retired_translation(entry.key.start_addr,
                                                           entry.key.code_hash);
                });
                (void)erase_records_at_locked(shard, addr, retired);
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
        shard.compiled.for_each([](const CompiledEntry& e) {
            release_record_pages(e.key, e.record.memory);
        });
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
    // quadratic and can take minutes in a large process. The result is
    // the same as the loop below. The page table only ever holds entries
    // for indexed records, and the pages are unmapped with the address space
    // so there is nothing to release into.
    bool owns_every_record = true;
    for (const Shard& shard : s_shards) {
        shard.compiled.for_each([&](const CompiledEntry& e) {
            if (e.record.memory != memory) owns_every_record = false;
        });
        if (!owns_every_record) break;
    }
    if (owns_every_record) {
        for (Shard& shard : s_shards) {
            shard.compiled.clear();
            shard.arena_publications.clear();
            shard.pages.clear();
            shard.records.store(0, std::memory_order_relaxed);
        }
        return;
    }
    for (Shard& shard : s_shards) {
        std::vector<GuestAddr> addresses;
        shard.compiled.for_each([&](const CompiledEntry& e) {
            if (e.record.memory == memory) addresses.push_back(e.key.start_addr);
        });
        for (const GuestAddr addr : addresses) {
            (void)erase_records_at_locked(shard, addr, [&](const CompiledEntry& e) {
                return e.record.memory == memory;
            });
        }
    }
}

bool JitCompileMemo::has_live_translation(GuestAddr address, bool is_64bit) noexcept {
    Shard& shard = shard_for(address);
    std::shared_lock<JitMemoLock> lock(shard.lock);
    bool found = false;
    shard.compiled.for_each_at(address, [&](const CompiledEntry& e) {
        found = found || (e.key.is_64bit == is_64bit && !e.record.requires_protection_lease &&
                          JitCodeArena::arena_code_live(e.record.code, e.record.arena_generation));
    });
    return found;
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

bool JitCompileMemo::make_room_for_key_locked(Shard& shard,
                                              const CompiledKey& key) noexcept {
    CompiledEntry existing;
    if (!shard.compiled.find(key, existing)) return true;
    if (JitCodeArena::arena_code_live(existing.record.code,
                                     existing.record.arena_generation)) return false;
    (void)erase_records_at_locked(shard, key.start_addr, [&](const CompiledEntry& entry) {
        return entry.key == key;
    });
    return true;
}

bool JitCompileMemo::publish_record_impl(const CompiledKey& key,
                                         const void* code, u64 generation,
                                         BuildRecordFn build, void* ctx) {
    Shard& shard = shard_for(key.start_addr);
    if (legacy_memo_locking()) {
        std::unique_lock<JitMemoLock> wlock(shard.lock);
        if (JitCodeArena::arena_code_live(code, generation) &&
            make_room_for_key_locked(shard, key)) {
            CompiledRecord record{};
            build(ctx, record);
            if (!shard.compiled.add(key, record)) return false;
            index_compiled_record_locked(shard, key, record,
                                         /*pages_retained=*/false);
            shard.publication_sequence.store(
                shard.publication_sequence.load(std::memory_order_relaxed) + 1,
                std::memory_order_release);
            return true;
        }
        return false;
    }

    {
        std::shared_lock<JitMemoLock> rlock(shard.lock);
        if (!JitCodeArena::arena_code_live(code, generation)) return false;
        CompiledEntry existing;
        if (shard.compiled.find(key, existing) &&
            JitCodeArena::arena_code_live(existing.record.code,
                                         existing.record.arena_generation)) return false;
    }

    // Declared before the lock so the record is freed after it is released.
    CompiledRecord record{};
    build(ctx, record);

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
        if (JitCodeArena::arena_code_live(code, generation) &&
            make_room_for_key_locked(shard, key) && shard.compiled.add(key, record)) {
            index_compiled_record_locked(shard, key, record,
                                         /*pages_retained=*/true);
            shard.publication_sequence.store(
                shard.publication_sequence.load(std::memory_order_relaxed) + 1,
                std::memory_order_release);
            inserted = true;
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
                shard.compiled.for_each_at(start, [&](const CompiledEntry& e) {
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
        CompiledEntry existing;
        if (!shard.compiled.find(key, existing) ||
            existing.record.arena_generation != victim.arena_generation ||
            !JitCodeArena::arena_code_live(existing.record.code,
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
        erased += erase_records_at_locked(
            shard, key.start_addr, [&](const CompiledEntry& e) { return e.key == key; });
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
    bool found = false;
    shard.compiled.for_each_at(block.start_addr, [&](const CompiledEntry& e) {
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
        shard.compiled.for_each([&](const CompiledEntry& e) {
            std::fprintf(f, "%llx %llx %u %d %u %u\n",
                         static_cast<unsigned long long>(e.key.start_addr),
                         static_cast<unsigned long long>(e.key.code_hash),
                         e.key.guest_size, e.key.is_64bit ? 1 : 0,
                         e.record.code_size, e.record.native_insns);
        });
    }
    std::fclose(f);
}

} // namespace vitreo::cpu::jit
