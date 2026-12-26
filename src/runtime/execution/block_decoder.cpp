// SPDX-License-Identifier: LGPL-2.1-only

/// @file block_decoder.cpp
/// @brief Decode a guest basic block for the JIT. See block_decoder.hpp.
///
/// GuestMappedByteReader streams a mapped window so unique-code compile
/// storms do not re-resolve guest memory for every instruction.

#include "runtime/execution/block_decoder.hpp"

#include "core/cpu/decode/decoder.hpp"
#include "core/cpu/decode/guest_mapped_reader.hpp"
#include "core/cpu/jit/block_cache.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/memory/guarded_copy.hpp"
#include "core/sync/spin_rwlock.hpp"

#include <vitreo/hash.hpp>
#include <algorithm>
#include <array>
#include <cstring>
#include <atomic>
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>
#include <malloc/malloc.h>

namespace vitreo::cli {

namespace {

// ---------------------------------------------------------------------------
// Process-wide decoded-block memo.
//
// `BlockCache` is per guest thread, so without this every thread that reaches
// an address decodes it again and holds its own 144-bytes-per-instruction
// copy. The same library code runs on dozens of threads across
// several processes, which showed up as ~838k live allocations and ~350 MB of
// malloc in one process, plus decode outweighing compile 105:16 in the CPU
// profile.
//
// The entry originally held only a WEAK reference, which made the memo
// almost useless in practice. `publish_compiled` releases the IR of a
// FULLY-NATIVE block -- the common, desirable case -- so its weak reference
// expired as soon as the first thread compiled it, and every one of the other
// 39 threads that later reached the same address missed and re-decoded from
// scratch. Measured on a live run: `decode_basic_block` was
// 30.5% of the execution loop's inclusive samples, and translation outweighed
// execution 5:1.
//
// The entry now holds a BOUNDED STRONG reference as well, charged against a
// retained-IR budget of the same shape as the compile memo's
// (`cpu::jit::memo_ir_admit`), capped by VITREO_DECODE_MEMO_IR_MB. That is
// what protects against the ~350 MB / ~838k live allocations the weak
// reference was guarding: over budget, a CLOCK (second-chance) scan evicts
// cold strong entries, and a publish that still cannot be admitted falls back
// to the old weak-only behaviour.
//
// The counter is deliberately SEPARATE from the compile memo's. That one is
// zeroed outright by `JitCompileMemo::clear_compile_memo`, on the (correct, for
// it) grounds that clearing the index drops every record it accounts for. A
// shared counter would be zeroed out from under this memo's live entries, and
// their later releases would underflow an unsigned counter into a value that
// permanently refuses admission.
//
// Dropping a strong reference is always safe for lifetime purposes: it only
// releases the MEMO's claim. A delegating block whose generated code baked
// `&instructions[i]` holds its own strong reference through its cache entry
// (see `publish_compiled` / `compiled_from_cache`), so eviction here can never
// leave live code pointing at freed IR, and never produces the documented
// null-array hazard -- the memo only ever hands out a complete array or misses.
//
// Correctness rests on `decode_basic_block` being a pure function of
// (addr, is_64bit, block bytes): the memo re-hashes the guest bytes over the
// remembered length on every hit, so self-modified code misses and re-decodes.
constexpr usize kNoClockSlot = ~usize{0};

struct DecodeMemoEntry {
    u64 code_hash{0};
    u32 byte_length{0};
    u32 instruction_count{0};
    bool ends_with_branch{false};
    bool traced_distant_guard{false};
    bool short_dynamic_transfer{false};
    bool is_64bit{false};
    /// Decode policy at insertion, including clean-image status.
    /// Every environment flag that can change what a
    /// decode produces belongs here: this memo is addressed by guest ADDRESS,
    /// so an entry decoded under one configuration is otherwise served to
    /// another. That was latent while the flags were process-constant
    /// statics; making them refreshable so tests can reach both arms is what
    /// exposed it.
    u32 decode_flags{0};
    /// Bytes charged to the retained-IR budget. 0 when weak-only.
    usize ir_bytes{0};
    /// Index into the part's clock, or kNoClockSlot when weak-only.
    usize clock_slot{kNoClockSlot};
    /// CLOCK reference bit. Set by readers under the shared lock, so it must
    /// be atomic: reader/reader concurrency is real, writer/reader is not.
    std::atomic<bool> used{false};
    /// Budgeted cross-thread retention. Null when admission was refused.
    std::shared_ptr<const cpu::jit::DecodedInsns::Storage> strong;
    /// Always set. The only source of a hit for a weak-only entry.
    std::weak_ptr<const cpu::jit::DecodedInsns::Storage> insns;
};

/// One of the memo's parts. Every thread that meets code for the first time
/// looks up, decodes and publishes: behind one lock, twelve threads doing so
/// at once spent 63% of their time waiting for it. An address belongs to one
/// part, and no caller holds two parts' locks except to try the second
/// (memo_evict_one).
struct alignas(128) DecodeMemoPart {
    SpinRwLock mutex;
    std::unordered_map<GuestAddr, DecodeMemoEntry> entries;
    /// CLOCK eviction ring over the STRONG entries only. Weak-only entries
    /// hold no budget, so they are reclaimed by the expiry sweep instead.
    std::vector<GuestAddr> clock;
    usize clock_hand{0};
    usize sweep_bucket{0};

    [[nodiscard]] DecodeMemoEntry* find(GuestAddr addr) noexcept {
        const auto it = entries.find(addr);
        return it == entries.end() ? nullptr : &it->second;
    }
};
constexpr usize kDecodeMemoParts = 64;
std::array<DecodeMemoPart, kDecodeMemoParts> g_decode_memo;

DecodeMemoPart& decode_memo_part(GuestAddr addr) noexcept {
    return g_decode_memo[(addr * 0x9E3779B97F4A7C15ull) >> 58];
}

/// Entries whose weak reference has expired cost a bucket each. Past this many
/// entries in a part, every insertion looks at its next few buckets for them.
/// Going over the whole map now and then instead held the lock, and every
/// other thread that had a block to decode, for tens of milliseconds.
constexpr usize kDecodeMemoSweepAt = (1u << 17) / kDecodeMemoParts;
constexpr usize kDecodeMemoSweepBuckets = 4;

std::atomic<u64> g_memo_hits{0};
std::atomic<u64> g_memo_miss_absent{0};
std::atomic<u64> g_memo_miss_key{0};
std::atomic<u64> g_memo_miss_expired{0};
std::atomic<u64> g_memo_miss_hash{0};
std::atomic<u64> g_memo_inserts{0};
std::atomic<u64> g_memo_strong_retained{0};
std::atomic<u64> g_memo_evictions{0};
std::atomic<u64> g_memo_admit_rejects{0};

bool decode_memo_enabled() {
    static const bool enabled =
        std::getenv("VITREO_JIT_NO_DECODE_MEMO") == nullptr;
    return enabled;
}

bool decode_memo_stats_enabled() {
    static const bool on = std::getenv("VITREO_DECODE_MEMO_STATS") != nullptr;
    return on;
}

// ---- Retained-IR budget for the strong half of the memo ----
std::atomic<usize> g_memo_ir_bytes{0};

/// set_decode_memo_out_of_sight: another thread rarely wants these arrays in a
/// program nobody is looking at.
constexpr usize kOutOfSightIrCap = usize{8} << 20;
std::atomic<bool> g_memo_out_of_sight{false};

usize memo_ir_cap() noexcept {
    static const usize cap = [] () -> usize {
        const char* e = std::getenv("VITREO_DECODE_MEMO_IR_MB");
        usize mb = 64;
        if (e && *e) {
            char* end = nullptr;
            const unsigned long long v = std::strtoull(e, &end, 10);
            if (end != e) mb = static_cast<usize>(v);
        }
        return mb << 20;
    }();
    return g_memo_out_of_sight.load(std::memory_order_relaxed)
               ? std::min(cap, kOutOfSightIrCap)
               : cap;
}

/// Reserve @p bytes against the budget, which all parts share.
bool memo_ir_admit(usize bytes) noexcept {
    const usize cap = memo_ir_cap();
    usize cur = g_memo_ir_bytes.load(std::memory_order_relaxed);
    do {
        if (cur + bytes > cap) return false;
    } while (!g_memo_ir_bytes.compare_exchange_weak(cur, cur + bytes,
                                                    std::memory_order_relaxed));
    return true;
}

/// Only what memo_ir_admit granted is ever released.
void memo_ir_release(usize bytes) noexcept {
    g_memo_ir_bytes.fetch_sub(bytes, std::memory_order_relaxed);
}

usize memo_ir_bytes() noexcept {
    return g_memo_ir_bytes.load(std::memory_order_relaxed);
}

void decode_memo_stats_dump() noexcept;

// ---------------------------------------------------------------------------
// Cached environment-derived decode flags.
//
// `getenv` takes a global lock and linear-scans `environ`; `__findenv_locked`
// measured 3.0% of running CPU in a live run purely because this was
// read on every decode. Index 0 is the 32-bit default, index 1 the 64-bit one,
// because the flag's default differs by mode. -1 means "not yet read".
std::atomic<i8> g_guarded_islands[2] = {std::atomic<i8>{-1},
                                        std::atomic<i8>{-1}};

bool guarded_terminal_islands_flag(bool is_64bit) noexcept {
    std::atomic<i8>& slot = g_guarded_islands[is_64bit ? 1 : 0];
    i8 v = slot.load(std::memory_order_relaxed);
    if (v < 0) {
        v = environment_flag_enabled("VITREO_JIT_GUARDED_TERMINAL_TRACES",
                                     is_64bit)
                ? i8{1}
                : i8{0};
        slot.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}

/// 32-bit traces: default ON.
///
/// They were opt-in against a recorded hazard -- "cold forward-Jcc exits can
/// carry the wrong continuation through long 32-bit transform walks, turning
/// finite map-load work into an unbounded CPU loop". That hazard was the
/// x64 trace bug, and the fix for it covered both bitnesses:
/// compute_omit_lazy_flags no longer models a forward Jcc whose target is
/// in-block as REJOINING the translation, and `flag_liveness.cpp` gates the
/// only remaining admission of that model on `block.is_64bit`. 32-bit has
/// been taking the conservative escaping rule ever since. Nobody re-measured
/// until now.
///
/// Worth it, and the reason is the block boundary, not the transition -- a
/// linked hop already bypasses the prologue (`CompiledBlock::link_entry`) and
/// costs ~28.7 ns, but the lazy-flag PUBLICATION at a block boundary is paid
/// in full. Differenced 60M-30M on tools/jit_bench/out32: cmp_jcc
/// 0.50 s -> 0.11 s (4.5x); alu, call_ret, flag_chain and submem_jcc all
/// neutral, nothing regresses. On a 32-bit guest the mechanism is visible
/// directly: blocks 91,156 -> 69,244, instructions per block 5.50 -> 8.54,
/// and blocks that publish lazy flags at their boundary 45,945 -> 13,099.
///
/// tools/stress moves <1.5% on every x86 row, because its kernels loop on
/// BACKWARD branches and traces only follow forward ones. VITREO_JIT_TRACES=0
/// to bisect.
// Index 0 is the 32-bit flag, index 1 the 64-bit one, matching
// g_guarded_islands. Cached in a refreshable slot rather than a function-local
// static for one reason: a `static const bool` reads the environment exactly
// once per process, so no test can ever exercise both arms, and the only test
// this gate had asserted its DEFAULT rather than its behaviour.
std::atomic<i8> g_trace_blocks[2] = {std::atomic<i8>{-1}, std::atomic<i8>{-1}};

bool trace_blocks_flag(bool is_64bit) noexcept {
    std::atomic<i8>& slot = g_trace_blocks[is_64bit ? 1 : 0];
    i8 v = slot.load(std::memory_order_relaxed);
    if (v < 0) {
        v = environment_flag_enabled(
                is_64bit ? "VITREO_JIT_TRACES64" : "VITREO_JIT_TRACES", true)
                ? i8{1}
                : i8{0};
        slot.store(v, std::memory_order_relaxed);
    }
    return v != 0;
}

bool trace_blocks_32() noexcept { return trace_blocks_flag(false); }

/// x64 traces: default ON. See the long note at the use site.
bool trace_blocks_64() noexcept { return trace_blocks_flag(true); }

/// Where a block's bytes come from.
struct CodeOrigin {
    /// Not the unchanged code of a loaded image: it can be rewritten.
    bool dynamic{false};
    /// Outside every image: emitted at run time, by a compiler that already
    /// chose it. A program's own code stays a program's code after a packer
    /// or a patch rewrote its page: most of it runs once or twice.
    bool generated{false};
};

/// Everything OTHER than the guest bytes that changes what a decode produces.
///
/// Folded into the decode memo's entries, so a run configured differently can
/// never be served another configuration's IR. Anything added to the decoder
/// that varies its output must be added here too -- that is the whole contract,
/// including the image status of the page where decoding starts.
u32 decode_flag_set(bool is_64bit, CodeOrigin origin) noexcept {
    u32 flags = 0;
    if (guarded_terminal_islands_flag(is_64bit)) flags |= 1u << 0;
    if (trace_blocks_32()) flags |= 1u << 1;
    if (trace_blocks_64()) flags |= 1u << 2;
    if (origin.dynamic) flags |= 1u << 3;
    if (origin.generated) flags |= 1u << 4;
    return flags;
}

/// Remove clock slot @p idx. Requires the part's unique lock.
void clock_remove_at(DecodeMemoPart& part, usize idx) {
    if (idx >= part.clock.size()) return;
    const GuestAddr moved = part.clock.back();
    part.clock[idx] = moved;
    part.clock.pop_back();
    if (idx < part.clock.size()) {
        if (DecodeMemoEntry* const e = part.find(moved)) e->clock_slot = idx;
    }
    if (part.clock_hand >= part.clock.size()) part.clock_hand = 0;
}

/// Drop one entry, returning any budget it held. Requires the part's unique
/// lock.
void memo_drop_locked(DecodeMemoPart& part, GuestAddr addr, DecodeMemoEntry& entry) {
    if (entry.ir_bytes != 0) {
        memo_ir_release(entry.ir_bytes);
    }
    const usize slot = entry.clock_slot;
    part.entries.erase(addr);
    if (slot != kNoClockSlot) clock_remove_at(part, slot);
}

/// One CLOCK sweep step: give a recently used entry a second chance, evict the
/// first entry that has not been touched since the hand last passed it.
/// Requires the part's unique lock. Returns false when nothing is evictable.
bool memo_evict_one_locked(DecodeMemoPart& part) {
    for (usize tries = 0, limit = part.clock.size() * 2 + 1;
         tries < limit && !part.clock.empty(); ++tries) {
        if (part.clock_hand >= part.clock.size()) part.clock_hand = 0;
        const GuestAddr addr = part.clock[part.clock_hand];
        DecodeMemoEntry* const entry = part.find(addr);
        if (entry == nullptr) {
            // Stale slot; the entry went away without its slot.
            clock_remove_at(part, part.clock_hand);
            continue;
        }
        if (entry->used.load(std::memory_order_relaxed)) {
            entry->used.store(false, std::memory_order_relaxed);
            ++part.clock_hand;
            continue;
        }
        memo_drop_locked(part, addr, *entry);
        g_memo_evictions.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

/// Make room in the budget: from @p own, whose unique lock the caller holds,
/// or from a part nobody is using, so an address in an empty part is not
/// refused while others hold the whole budget.
bool memo_evict_one(DecodeMemoPart& own) {
    if (memo_evict_one_locked(own)) return true;
    for (DecodeMemoPart& part : g_decode_memo) {
        if (&part == &own) continue;
        std::unique_lock<SpinRwLock> lock(part.mutex, std::try_to_lock);
        if (lock.owns_lock() && memo_evict_one_locked(part)) return true;
    }
    return false;
}

/// Look at the next few buckets, wherever the last call stopped, and drop the
/// expired weak-only entries in them. A strong entry holds budget, so it must
/// go out through memo_drop_locked. Requires the part's unique lock.
void memo_sweep_expired_locked(DecodeMemoPart& part) {
    if (part.entries.size() < kDecodeMemoSweepAt) return;
    for (usize i = 0; i < kDecodeMemoSweepBuckets; ++i) {
        if (part.sweep_bucket >= part.entries.bucket_count()) part.sweep_bucket = 0;
        std::array<GuestAddr, 8> gone;
        usize n = 0;
        for (auto it = part.entries.begin(part.sweep_bucket);
             it != part.entries.end(part.sweep_bucket) && n < gone.size(); ++it) {
            if (it->second.ir_bytes == 0 && it->second.insns.expired()) {
                gone[n++] = it->first;
            }
        }
        for (usize k = 0; k < n; ++k) part.entries.erase(gone[k]);
        ++part.sweep_bucket;
    }
}

void decode_memo_sizes(usize& entries, usize& strong_entries) noexcept {
    entries = strong_entries = 0;
    for (DecodeMemoPart& part : g_decode_memo) {
        std::shared_lock<SpinRwLock> rlock(part.mutex);
        entries += part.entries.size();
        strong_entries += part.clock.size();
    }
}

void decode_memo_stats_dump() noexcept {
    usize entries = 0;
    usize strong_entries = 0;
    decode_memo_sizes(entries, strong_entries);
    const u64 hits = g_memo_hits.load(std::memory_order_relaxed);
    const u64 absent = g_memo_miss_absent.load(std::memory_order_relaxed);
    const u64 key = g_memo_miss_key.load(std::memory_order_relaxed);
    const u64 expired = g_memo_miss_expired.load(std::memory_order_relaxed);
    const u64 hash = g_memo_miss_hash.load(std::memory_order_relaxed);
    const u64 misses = absent + key + expired + hash;
    const u64 total = hits + misses;
    std::fprintf(stderr,
        "[decode-memo pid=%d] decodes=%llu hit=%llu (%.1f%%) miss: absent=%llu "
        "key=%llu expired=%llu hash=%llu | inserted=%llu strong=%llu "
        "evicted=%llu over_budget=%llu | entries=%zu strong_entries=%zu "
        "retained IR=%.1f MB\n",
        static_cast<int>(::getpid()),
        static_cast<unsigned long long>(total),
        static_cast<unsigned long long>(hits),
        total ? 100.0 * static_cast<double>(hits) /
                    static_cast<double>(total)
              : 0.0,
        static_cast<unsigned long long>(absent),
        static_cast<unsigned long long>(key),
        static_cast<unsigned long long>(expired),
        static_cast<unsigned long long>(hash),
        static_cast<unsigned long long>(
            g_memo_inserts.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_memo_strong_retained.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_memo_evictions.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            g_memo_admit_rejects.load(std::memory_order_relaxed)),
        entries, strong_entries,
        static_cast<double>(memo_ir_bytes()) / (1024.0 * 1024.0));
}

void decode_memo_stats_arm_atexit() noexcept {
    static std::once_flag once;
    std::call_once(once, [] { std::atexit(decode_memo_stats_dump); });
}

/// FNV-1a over @p len guest bytes at @p addr. Matches the block-byte hash the
/// compile memo uses. Returns false when the range is not fully readable.
bool hash_block_bytes(GuestMemory& memory, GuestAddr addr, u32 len,
                      u64& out) {
    if (len == 0) {
        return false;
    }
    // Instruction bytes: fetch access, so an execute-only (PAGE_EXECUTE)
    // block hashes like any other.
    if (const Byte* mapped = memory.fetch_ptr(addr, len)) {
        return guarded_fnv1a64(mapped, len, out);
    }
    // A block crossing two mappings: hash byte by byte.
    u64 hash = kFnv1a64OffsetBasis;
    for (u32 i = 0; i < len; ++i) {
        auto byte = memory.fetch_u8(addr + i);
        if (byte.is_err()) {
            return false;
        }
        const Byte b = byte.value();
        hash = fnv1a64_bytes(&b, 1, hash);
    }
    out = hash;
    return true;
}

/// decode_basic_block's memo probe. Returns true when @p block was filled
/// from a live memo entry whose guest bytes still hash the same.
[[gnu::always_inline]] inline bool decode_memo_lookup(
    GuestMemory& memory, GuestAddr addr, bool is_64bit, u32 decode_flags,
    cpu::jit::BasicBlock& block) {
    if (decode_memo_stats_enabled()) decode_memo_stats_arm_atexit();
    u64 cand_hash = 0;
    u32 cand_byte_length = 0;
    u32 cand_instruction_count = 0;
    bool cand_ends_with_branch = false;
    bool cand_distant_guard = false;
    bool cand_short_transfer = false;
    std::shared_ptr<const cpu::jit::DecodedInsns::Storage> insns;
    enum class Probe { Absent, KeyMismatch, Expired, Live } probe =
        Probe::Absent;
    {
        DecodeMemoPart& part = decode_memo_part(addr);
        std::shared_lock<SpinRwLock> rlock(part.mutex);
        DecodeMemoEntry* const entry = part.find(addr);
        if (entry == nullptr) {
            probe = Probe::Absent;
        } else if (entry->is_64bit != is_64bit ||
                   entry->decode_flags != decode_flags) {
            probe = Probe::KeyMismatch;
        } else {
            // Take the array before hashing: an entry whose IR is gone is
            // a miss no matter what the bytes say.
            insns = entry->strong ? entry->strong : entry->insns.lock();
            if (insns) {
                cand_hash = entry->code_hash;
                cand_byte_length = entry->byte_length;
                cand_instruction_count = entry->instruction_count;
                cand_ends_with_branch = entry->ends_with_branch;
                cand_distant_guard = entry->traced_distant_guard;
                cand_short_transfer = entry->short_dynamic_transfer;
                // CLOCK reference bit. Cheap enough to set under the
                // shared lock; a lost update only costs one extra pass.
                entry->used.store(true, std::memory_order_relaxed);
                probe = Probe::Live;
            } else {
                probe = Probe::Expired;
            }
        }
    }
    switch (probe) {
    case Probe::Absent:
        g_memo_miss_absent.fetch_add(1, std::memory_order_relaxed);
        break;
    case Probe::KeyMismatch:
        g_memo_miss_key.fetch_add(1, std::memory_order_relaxed);
        break;
    case Probe::Expired:
        g_memo_miss_expired.fetch_add(1, std::memory_order_relaxed);
        break;
    case Probe::Live: {
        u64 now_hash = 0;
        if (hash_block_bytes(memory, addr, cand_byte_length, now_hash) &&
            now_hash == cand_hash) {
            block.instructions = cpu::jit::DecodedInsns{std::move(insns)};
            block.byte_length = cand_byte_length;
            block.instruction_count = cand_instruction_count;
            block.ends_with_branch = cand_ends_with_branch;
            block.traced_distant_guard = cand_distant_guard;
            block.short_dynamic_transfer = cand_short_transfer;
            // Only a decode that did not fail is memoized.
            block.decode_complete = true;
            g_memo_hits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        g_memo_miss_hash.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    }
    return false;
}

/// decode_basic_block's per-instruction block-end classification.
[[gnu::always_inline]] inline void classify_block_end(
    cpu::Opcode opcode, bool& is_branch, bool& is_conditional_branch) {
    switch (opcode) {
    case cpu::Opcode::JMP_REL8:   case cpu::Opcode::JMP_REL32:
    case cpu::Opcode::JMP_RM32:   case cpu::Opcode::JMP_RM64:
    case cpu::Opcode::JMP_M16_16: case cpu::Opcode::JMP_M16_32:
    case cpu::Opcode::JMP_M16_64:
    case cpu::Opcode::CALL_REL32: case cpu::Opcode::CALL_RM32:
    case cpu::Opcode::CALL_RM64:
    case cpu::Opcode::CALL_M16_16: case cpu::Opcode::CALL_M16_32:
    case cpu::Opcode::CALL_M16_64:
    case cpu::Opcode::RET_NEAR:   case cpu::Opcode::RET_NEAR_IMM16:
    case cpu::Opcode::RET_FAR:    case cpu::Opcode::RET_FAR_IMM16:
    case cpu::Opcode::IRETQ:
    case cpu::Opcode::INT_3:      case cpu::Opcode::UD2:
        is_branch = true;
        break;
    case cpu::Opcode::JZ_REL8:    case cpu::Opcode::JZ_REL32:
    case cpu::Opcode::JNZ_REL8:   case cpu::Opcode::JNZ_REL32:
    case cpu::Opcode::JB_REL8:    case cpu::Opcode::JB_REL32:
    case cpu::Opcode::JNB_REL8:   case cpu::Opcode::JNB_REL32:
    case cpu::Opcode::JBE_REL8:   case cpu::Opcode::JBE_REL32:
    case cpu::Opcode::JNBE_REL8:  case cpu::Opcode::JNBE_REL32:
    case cpu::Opcode::JL_REL8:    case cpu::Opcode::JL_REL32:
    case cpu::Opcode::JNL_REL8:   case cpu::Opcode::JNL_REL32:
    case cpu::Opcode::JLE_REL8:   case cpu::Opcode::JLE_REL32:
    case cpu::Opcode::JNLE_REL8:  case cpu::Opcode::JNLE_REL32:
    case cpu::Opcode::JS_REL8:    case cpu::Opcode::JS_REL32:
    case cpu::Opcode::JNS_REL8:   case cpu::Opcode::JNS_REL32:
    case cpu::Opcode::JO_REL8:    case cpu::Opcode::JO_REL32:
    case cpu::Opcode::JNO_REL8:   case cpu::Opcode::JNO_REL32:
    case cpu::Opcode::JP_REL8:    case cpu::Opcode::JP_REL32:
    case cpu::Opcode::JNP_REL8:   case cpu::Opcode::JNP_REL32:
    case cpu::Opcode::LOOP_REL8:
    case cpu::Opcode::JECXZ_REL8: case cpu::Opcode::JRCXZ_REL8:
        is_conditional_branch = true;
        is_branch = true;
        break;
    // POPF and IRET can set EFLAGS.TF, which takes effect on the very
    // next instruction (Intel SDM Vol. 3B, single-step exception), so
    // nothing after them may run from the same block.
    case cpu::Opcode::POPF:
    case cpu::Opcode::POPFQ:
    case cpu::Opcode::IRET:
    case cpu::Opcode::IRETD:
    case cpu::Opcode::INT_IMM8:
    case cpu::Opcode::SYSCALL:
    case cpu::Opcode::SYSENTER:
    case cpu::Opcode::SYSEXIT:
        is_branch = true;
        break;
    default:
        break;
    }
}

/// decode_basic_block's decode loop: fills @p block from guest bytes at
/// @p addr. Returns true when an instruction failed to decode.
template <typename Reader>
bool decode_block_instructions(Reader& reader, GuestAddr addr,
                               bool is_64bit, bool guarded_terminal_islands,
                               CodeOrigin origin, cpu::jit::BasicBlock& block) {
    const bool dynamic_code = origin.dynamic;
    // Long-mode traces amortize prologue/exit/link overhead across branch-
    // dense straight-line regions. Keep the probe bounded, but large enough
    // for common 16/32-way unrolled loops to reach their counted backedge in
    // one translation instead of being split into four linked blocks.
    constexpr u32 MAX_BLOCK_INSNS = 192;
    // How many Jccs one trace may absorb. Tunable so a miscompiled
    // trace can be bisected by depth: the first value that stops reproducing
    // names the Jcc that breaks it.
    static const u32 MAX_TRACE_JCCS = []() -> u32 {
        const char* e = std::getenv("VITREO_JIT_MAX_TRACE_JCCS");
        return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : 32u;
    }();
    // How many forward JMPs one trace may run through (0 = end at the first).
    static const u32 MAX_TRACE_JMPS = []() -> u32 {
        const char* e = std::getenv("VITREO_JIT_MAX_TRACE_JMPS");
        return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 0)) : 4u;
    }();
    // A trace this long no longer runs through a JMP or past a distant exit:
    // what follows also has a block of its own, so every further instruction
    // is a second copy, while the jump it saves is spread over more of them.
    constexpr u32 MAX_EXTENDED_INSNS = 64;
    const bool trace_blocks = trace_blocks_32();
    // DEFAULT OFF, and the reason is measured, not inherited. x64 traces are
    // a large, real win on the bench kernels -- cmp_jcc 14.1 -> 6.7 ns
    // (3.8x -> 1.8x the host runner), cmp_mov_jcc 6.1x -> 4.1x, CMP 11.00 -> 4.84
    // emitted ARM/x86, blocks 133 -> 100 -- because an x64 block otherwise
    // ENDS at its first conditional branch, so `cmp; jcc` pays a 12-word
    // prologue, a full lazy-flag publication and an epilogue per TWO guest
    // instructions.
    //
    // And they break a real application. A multi-process launcher dies
    // 16,368 instructions in with a null dereference at RIP=0x14009ea3b,
    // reproducibly, under both memory models; the same binary with this flag
    // off reaches 17 processes and paints windows. Bisected away from the 64-bit lazy-flag deferral
    // (VITREO_JIT_NO_DEFER64=1 does not change it), so the fault is in trace
    // formation itself -- the same "cold forward-Jcc exits can carry the
    // wrong continuation" hazard recorded above for 32-bit, now confirmed to
    // apply to x64.
    //
    // On by default. The fault this once had was not in trace
    // formation itself but in a disagreement it exposed: compute_omit_lazy_flags
    // modelled a forward Jcc whose target is in-block as REJOINING the
    // translation, so a later in-block full-flag writer was taken to dominate
    // both edges and the publisher's lazy record was omitted. control.cpp
    // compiles every such Jcc as queue_mid_block_jcc_exit -- the block EXITS
    // there -- so the taken edge left with AF/PF live only in the record that
    // had just been dropped, and the successor could evaluate a condition off
    // stale flags. Before traces a Jcc's target was never in-block, so the
    // path never ran; the same mismatch is the recorded 32-bit trace hazard.
    // Guarded by JitParity64Test.TracedForwardJccIntoBlockKeepsPublisherFlags,
    // which is verified to FAIL against the restored bug.
    //
    // Worth it: cmp_jcc 14.1 -> 6.8 ns (3.7x -> 1.7x the host runner), cmp_mov_jcc
    // 6.5x -> 4.9x, many_blocks 2.4x -> 2.1x, CMP 11.00 -> 4.84 emitted
    // ARM/x86; the same launcher reaches the same 17 processes and windows
    // as with traces off. VITREO_JIT_TRACES64=0 to bisect.
    const bool trace_blocks64 = trace_blocks_64();
    const bool reuse_instructions = dynamic_code && decode_memo_enabled();
    auto mode = is_64bit ? cpu::DecodeMode::Mode64 : cpu::DecodeMode::Mode32;
    u64 rip = addr;
    u32 trace_jccs = 0;
    u32 trace_jmps = 0;
    u32 first_distant_guard = MAX_BLOCK_INSNS;
    bool expect_guarded_terminal = false;
    bool expect_guarded_call = false;
    bool followed_call_guard = false;
    u64 guarded_terminal_target = 0;
    // Initialize only a short block's worth of scratch on the cold path.
    // DecodedInstruction's default member initializers make even an array
    // without {} initialize every operand in all 192 slots. Longer traces
    // spill on demand; the published array still retains exactly its size.
    constexpr u32 kInlineInsns = 16;
    std::array<cpu::DecodedInstruction, kInlineInsns> decoded{};
    std::vector<cpu::DecodedInstruction> overflow;
    bool decode_failed = false;
    for (u32 i = 0; i < MAX_BLOCK_INSNS; ++i) {
        cpu::DecodedInstruction instr{};
        const auto err = [&] {
            if constexpr (std::is_same_v<Reader, cpu::GuestMappedByteReader>) {
                if (reuse_instructions) return reader.decode_cached(mode, instr);
            }
            return cpu::decode_instruction(reader, mode, instr);
        }();
        if (err != cpu::DecodeError::Success) {
            decode_failed = true;
            break;
        }

        if (block.instruction_count < kInlineInsns) {
            decoded[block.instruction_count] = instr;
        } else {
            if (overflow.empty()) {
                overflow.reserve(MAX_BLOCK_INSNS);
                overflow.assign(decoded.begin(), decoded.end());
            }
            overflow.push_back(instr);
        }
        block.instruction_count++;
        rip += instr.length;

        const bool guarded_ud2 = guarded_terminal_islands &&
            expect_guarded_terminal && instr.opcode == cpu::Opcode::UD2 &&
            rip == guarded_terminal_target;
        // A short conditional branch over argument setup and a direct
        // call can keep the taken path in one translation. Retain both
        // original instructions for decoding, SMC coverage and fallback.
        // Do not extend the fetch into a new page or chain multiple skips.
        const bool guarded_call = expect_guarded_call &&
            instr.opcode == cpu::Opcode::CALL_REL32 && rip == guarded_terminal_target &&
            (rip >> GuestImageRegistry::kPageShift) == (addr >> GuestImageRegistry::kPageShift);
        expect_guarded_call = expect_guarded_terminal && !followed_call_guard &&
            is_64bit && dynamic_code && instr.opcode == cpu::Opcode::MOV_R32_IMM32 &&
            block.instruction_count < kInlineInsns && rip < guarded_terminal_target;
        // Only UD2 may be skipped directly after the Jcc.
        expect_guarded_terminal = false;

        // End block on control-flow instructions
        bool is_branch = false;
        bool is_conditional_branch = false;
        classify_block_end(instr.opcode, is_branch, is_conditional_branch);

        if (is_branch) {
            block.ends_with_branch = true;
            if (guarded_call) {
                followed_call_guard = true;
                continue;
            }
            if (guarded_ud2) {
                // Retain UD2 in the IR. The forward Jcc compiles to an
                // in-block branch over its cold delegate, while an untaken
                // edge still executes UD2 and raises #UD through the existing
                // interpreter path. Standalone and non-exactly-skipped UD2s
                // continue to terminate blocks below.
                continue;
            }
            // 64-bit traces are gated separately from the 32-bit ones: the
            // recorded hazard (cold forward-Jcc exits carrying the wrong
            // continuation through long 32-bit transform walks) was measured
            // on 32-bit map-load code, and x64 blocks pay far more for
            // stopping here -- a 2-instruction `cmp; jcc` block spends a
            // 12-word prologue, a full lazy-flag publication and an epilogue
            // per two guest instructions. VITREO_JIT_TRACES64=1 to measure.
            const bool traces_here = is_64bit ? trace_blocks64 : trace_blocks;
            // A short forward JMP (the end of an if arm, the entry of a loop
            // that tests at the bottom) goes on at its target: a jump to
            // another block costs a tail, a fetch from a cold cache line and
            // a flag record nobody may need. The JMP stays in the block as a
            // NOP that also covers the bytes it skips, so the block is still
            // one run of guest bytes, RIP still advances by `length`, and a
            // write to the skipped bytes retires the block like any other.
            // A Jcc into the skipped bytes leaves the block, as every target
            // that is not one of its instructions does.
            if (trace_blocks64 && is_64bit && trace_jmps < MAX_TRACE_JMPS &&
                block.instruction_count <= MAX_EXTENDED_INSNS &&
                (instr.opcode == cpu::Opcode::JMP_REL8 ||
                 instr.opcode == cpu::Opcode::JMP_REL32) &&
                (instr.operands[0].type == cpu::OperandType::Rel8 ||
                 instr.operands[0].type == cpu::OperandType::Rel32)) {
                const i64 gap = static_cast<i64>(instr.operands[0].imm);
                constexpr i64 kMaxLength = std::numeric_limits<decltype(instr.length)>::max();
                if (gap >= 0 && gap + instr.length <= kMaxLength &&
                    (rip - 1) >> GuestImageRegistry::kPageShift ==
                        (rip + static_cast<u64>(gap)) >> GuestImageRegistry::kPageShift &&
                    reader.skip(static_cast<usize>(gap))) {
                    cpu::DecodedInstruction& kept = overflow.empty()
                        ? decoded[block.instruction_count - 1] : overflow.back();
                    const u8 length = static_cast<u8>(instr.length + gap);
                    kept = cpu::DecodedInstruction{};
                    kept.opcode = cpu::Opcode::NOP;
                    kept.length = length;
                    rip += static_cast<u64>(gap);
                    block.ends_with_branch = false;
                    ++trace_jmps;
                    continue;
                }
            }
            if (traces_here && is_conditional_branch &&
                trace_jccs < MAX_TRACE_JCCS && instr.operand_count != 0) {
                const u64 target = rip + static_cast<u64>(
                    static_cast<i64>(instr.operands[0].imm));
                // Trace the fall-through, never fetch the taken target.
                // Generated code often branches to a distant shared slow
                // path. Splitting there pays another compile and link for
                // each guard. Keep local backedges as block terminators.
                // VITREO_JIT_TRACE_SPAN=0 keeps the old unlimited span.
                static const bool explicit_span = std::getenv("VITREO_JIT_TRACE_SPAN") != nullptr;
                static const u64 kSpan = []() -> u64 {
                    const char* e = std::getenv("VITREO_JIT_TRACE_SPAN");
                    if (e == nullptr) return 128u;
                    return static_cast<u64>(std::strtoul(e, nullptr, 0));
                }();
                const bool short_forward =
                    target > rip && (kSpan == 0 || target - rip <= kSpan);
                // Image code goes past forward ones only, and only while the
                // trace is short (MAX_EXTENDED_INSNS).
                const bool distant_exit = !short_forward && !explicit_span &&
                    (dynamic_code || (is_64bit && target > rip &&
                                      block.instruction_count <= MAX_EXTENDED_INSNS)) &&
                    instr.operands[0].type == cpu::OperandType::Rel32 &&
                    (addr >> GuestImageRegistry::kPageShift) ==
                        (rip >> GuestImageRegistry::kPageShift) &&
                    (target > rip || (target < addr && addr - target > kSpan));
                if (distant_exit && origin.generated && first_distant_guard == MAX_BLOCK_INSNS)
                    first_distant_guard = block.instruction_count;
                if (short_forward || distant_exit) {
                    ++trace_jccs;
                    if (guarded_terminal_islands) {
                        expect_guarded_terminal = true;
                        guarded_terminal_target = target;
                    }
                    continue;
                }
            }
            // Straight-line generated call sequences can otherwise pay
            // for a separate promotion at each return address. Keep the
            // normal policy for local backedges and large blocks. A
            // guarded call or return can go directly to optimized IR,
            // but never make its short multi-exit stencil permanent.
            if (origin.generated && block.instruction_count <= kInlineInsns) {
                using cpu::Opcode;
                bool tail_jump = false;
                if (instr.opcode == Opcode::JMP_REL32 && instr.operand_count != 0) {
                    const i64 delta = static_cast<i64>(instr.operands[0].imm);
                    constexpr i64 page = i64{1} << GuestImageRegistry::kPageShift;
                    tail_jump = delta >= 0 || delta < -page;
                }
                const bool call_or_return = instr.opcode == Opcode::CALL_REL32 ||
                    instr.opcode == Opcode::RET_NEAR || instr.opcode == Opcode::RET_NEAR_IMM16;
                block.short_dynamic_transfer = trace_jccs == 0
                    ? call_or_return || tail_jump
                    : call_or_return && block.instruction_count > 8;
            }
            break;
        }
    }

    if (overflow.empty()) {
        block.instructions.assign(
            decoded.begin(), decoded.begin() + block.instruction_count);
    } else {
        block.instructions.assign(overflow.begin(), overflow.end());
    }
    block.traced_distant_guard = (followed_call_guard && origin.generated) ||
        block.instruction_count > first_distant_guard;
    block.byte_length = static_cast<u32>(rip - addr);
    block.decode_complete = !decode_failed && block.instruction_count != 0;
    return decode_failed;
}

/// decode_basic_block's memo publication of a completely decoded block.
void publish_decode_memo(GuestMemory& memory, GuestAddr addr, bool is_64bit,
                         u32 decode_flags, cpu::jit::BasicBlock& block) {
    u64 code_hash = 0;
    auto shared = block.instructions.share();
    if (shared && hash_block_bytes(memory, addr, block.byte_length,
                                   code_hash)) {
        const usize ir_bytes =
            shared->size() * sizeof(cpu::DecodedInstruction);
        DecodeMemoPart& part = decode_memo_part(addr);
        std::unique_lock<SpinRwLock> wlock(part.mutex);
        memo_sweep_expired_locked(part);
        // Overwrite: a differing hash at the same address means the code
        // changed, and the newest decode is the live one. Drop through the
        // budget-aware path so the old array's bytes are returned.
        if (DecodeMemoEntry* const old = part.find(addr)) {
            memo_drop_locked(part, addr, *old);
        }

        // Retain a strong reference within the process-wide budget, so a
        // fully-native block (whose cache entry releases its IR in
        // publish_compiled) stays memoized for the other guest threads.
        bool strong = ir_bytes != 0;
        if (strong) {
            while (!memo_ir_admit(ir_bytes)) {
                if (!memo_evict_one(part)) {
                    strong = false;
                    g_memo_admit_rejects.fetch_add(
                        1, std::memory_order_relaxed);
                    break;
                }
            }
        }

        DecodeMemoEntry& entry = part.entries[addr];
        entry.code_hash = code_hash;
        entry.byte_length = block.byte_length;
        entry.instruction_count = block.instruction_count;
        entry.ends_with_branch = block.ends_with_branch;
        entry.traced_distant_guard = block.traced_distant_guard;
        entry.short_dynamic_transfer = block.short_dynamic_transfer;
        entry.is_64bit = is_64bit;
        entry.decode_flags = decode_flags;
        entry.used.store(true, std::memory_order_relaxed);
        entry.insns = shared;
        if (strong) {
            entry.ir_bytes = ir_bytes;
            entry.strong = std::move(shared);
            entry.clock_slot = part.clock.size();
            part.clock.push_back(addr);
            g_memo_strong_retained.fetch_add(1, std::memory_order_relaxed);
        }
        const u64 n =
            g_memo_inserts.fetch_add(1, std::memory_order_relaxed) + 1;
        wlock.unlock();
        // Periodic, not only atexit: a guest process that is SIGKILLed
        // (or never exits) still leaves its last line in the log.
        if (decode_memo_stats_enabled() && (n % 20000u) == 0u) {
            decode_memo_stats_dump();
        }
    }
}

} // namespace

cpu::jit::BasicBlock decode_basic_block(GuestMemory& memory, GuestAddr addr,
                                         bool is_64bit) {
    cpu::jit::BasicBlock block;
    block.start_addr = addr;
    block.is_64bit = is_64bit;

    const bool memo_on = decode_memo_enabled();
    // x64 trace extension: keep a terminal instruction in the cold
    // fall-through arm when the immediately preceding forward Jcc skips it
    // exactly. The JIT can then branch directly to the instruction after the
    // island while preserving the terminal instruction for the untaken path.
    // Cached: reading this with getenv on every decode cost 3.0% of running
    // CPU in a live run. Same-process A/B tests call
    // refresh_decode_env_flags() after mutating the environment.
    const bool guarded_terminal_islands =
        guarded_terminal_islands_flag(is_64bit);
    GuestImageIdentity image{};
    CodeOrigin origin;
    origin.dynamic = !memory.images().lookup_clean(addr, 1, image);
    origin.generated = origin.dynamic && !memory.images().contains(addr);
    const u32 decode_flags = decode_flag_set(is_64bit, origin);
    if (memo_on) {
        if (decode_memo_lookup(memory, addr, is_64bit, decode_flags,
                               block)) {
            return block;
        }
    }

    cpu::GuestMappedByteReader reader(memory, addr);
    const bool decode_failed = decode_block_instructions(
        reader, addr, is_64bit, guarded_terminal_islands, origin, block);

    // A failed decode depends on bytes/protection after the successful
    // prefix, which its hash does not cover. Do not memoize that prefix:
    // mapping the next page or repairing an undecodable suffix must allow
    // the next lookup to discover the now-complete block.
    if (memo_on && !decode_failed && block.byte_length != 0) {
        publish_decode_memo(memory, addr, is_64bit, decode_flags, block);
    }
    return block;
}

cpu::jit::BasicBlock decode_basic_block_snapshot(std::span<const u8> bytes,
                                                 GuestAddr addr, bool is_64bit) {
    cpu::jit::BasicBlock block;
    block.start_addr = addr;
    block.is_64bit = is_64bit;
    cpu::MemoryByteReader reader(bytes.data(), bytes.size());
    decode_block_instructions(reader, addr, is_64bit,
                              guarded_terminal_islands_flag(is_64bit), CodeOrigin{}, block);
    return block;
}

bool rematerialize_block_instructions(GuestMemory& memory,
                                      cpu::jit::BasicBlock& block) {
    if (block.instructions.size() == block.instruction_count &&
        block.instruction_count != 0) {
        return true;
    }
    if (block.instruction_count == 0) return false;

    // Re-entrancy: decode_basic_block only reads guest memory and the decode
    // memo. It never enters guest code, never calls the JIT, and never
    // touches a BlockCache, so this cannot recurse into compilation or into
    // this function. The lock it takes (a DecodeMemoPart's) is a leaf lock,
    // held only for the duration of one map operation and never held by any
    // caller of this function.
    cpu::jit::BasicBlock fresh =
        decode_basic_block(memory, block.start_addr, block.is_64bit);

    // Adopt only on an exact shape match. Anything else means the bytes behind
    // this cache entry changed, and its compiled code (and any block that
    // linked to it) describes code that no longer exists.
    const bool ok = fresh.instruction_count == block.instruction_count &&
                    fresh.byte_length == block.byte_length &&
                    fresh.ends_with_branch == block.ends_with_branch &&
                    fresh.instructions.size() == block.instruction_count;
    cpu::jit::note_decoded_redecode(ok);
    if (!ok) return false;

    block.instructions = std::move(fresh.instructions);
    block.instructions_released = false;
    // The fresh decode is authoritative (a block adopted from the shared
    // memo arrives without knowing it).
    block.decode_complete = fresh.decode_complete;
    block.traced_distant_guard = fresh.traced_distant_guard;
    block.short_dynamic_transfer = fresh.short_dynamic_transfer;
    return true;
}

void refresh_decode_env_flags() noexcept {
    g_guarded_islands[0].store(-1, std::memory_order_relaxed);
    g_guarded_islands[1].store(-1, std::memory_order_relaxed);
    g_trace_blocks[0].store(-1, std::memory_order_relaxed);
    g_trace_blocks[1].store(-1, std::memory_order_relaxed);
}

DecodeMemoStats decode_memo_stats() noexcept {
    DecodeMemoStats s;
    s.hits = g_memo_hits.load(std::memory_order_relaxed);
    s.miss_absent = g_memo_miss_absent.load(std::memory_order_relaxed);
    s.miss_key = g_memo_miss_key.load(std::memory_order_relaxed);
    s.miss_expired = g_memo_miss_expired.load(std::memory_order_relaxed);
    s.miss_hash = g_memo_miss_hash.load(std::memory_order_relaxed);
    s.inserts = g_memo_inserts.load(std::memory_order_relaxed);
    s.strong_retained = g_memo_strong_retained.load(std::memory_order_relaxed);
    s.evictions = g_memo_evictions.load(std::memory_order_relaxed);
    s.admit_rejects = g_memo_admit_rejects.load(std::memory_order_relaxed);
    decode_memo_sizes(s.entries, s.strong_entries);
    s.retained_bytes = memo_ir_bytes();
    return s;
}

void set_decode_memo_out_of_sight(bool out_of_sight) noexcept {
    if (g_memo_out_of_sight.exchange(out_of_sight, std::memory_order_relaxed) ==
            out_of_sight ||
        !out_of_sight) {
        return;
    }
    // A few of each part in turn: a thread that wants a block gets its lock in
    // between.
    for (bool more = true; more;) {
        more = false;
        for (DecodeMemoPart& part : g_decode_memo) {
            std::unique_lock<SpinRwLock> wlock(part.mutex);
            for (usize i = 0; i < 16 && memo_ir_bytes() > memo_ir_cap(); ++i) {
                if (!memo_evict_one_locked(part)) break;
                more = true;
            }
        }
    }
    // The freed arrays are scattered; without this the allocator keeps their
    // pages for the process's next allocations, which may never come.
    (void)malloc_zone_pressure_relief(nullptr, 0);
}

void reset_decode_memo() noexcept {
    for (DecodeMemoPart& part : g_decode_memo) {
        std::unique_lock<SpinRwLock> wlock(part.mutex);
        for (const auto& [addr, e] : part.entries) {
            if (e.ir_bytes != 0) memo_ir_release(e.ir_bytes);
        }
        part.entries.clear();
        part.clock.clear();
        part.clock_hand = 0;
        part.sweep_bucket = 0;
    }
    g_memo_hits.store(0, std::memory_order_relaxed);
    g_memo_miss_absent.store(0, std::memory_order_relaxed);
    g_memo_miss_key.store(0, std::memory_order_relaxed);
    g_memo_miss_expired.store(0, std::memory_order_relaxed);
    g_memo_miss_hash.store(0, std::memory_order_relaxed);
    g_memo_inserts.store(0, std::memory_order_relaxed);
    g_memo_strong_retained.store(0, std::memory_order_relaxed);
    g_memo_evictions.store(0, std::memory_order_relaxed);
    g_memo_admit_rejects.store(0, std::memory_order_relaxed);
}


}  // namespace vitreo::cli
