// SPDX-License-Identifier: LGPL-2.1-only

/// @file jit_inval_stats.hpp
/// @brief VITREO_JIT_INVAL_STATS=1: why translated blocks are invalidated and
///        whether their recompilation saw different guest bytes.
///
/// Diagnostics only. Every hook is a single relaxed load of `g_enabled` when
/// off. Prints a per-process line roughly every two seconds so a killed child
/// still reports.

#pragma once

#include "core/memory/exec_write_source.hpp"
#include "core/cpu/jit/core_jit_switches.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <pthread.h>
#include <unistd.h>
#include <unordered_map>

namespace vitreo::cpu::jit::inval_stats {

using Source = exec_write_source::Source;
constexpr u32 kSourceCount = exec_write_source::kCount;

inline const bool g_enabled = switches::core_jit::jit_inval_stats.enabled();

inline std::atomic<u64> g_events[kSourceCount]{};
inline std::atomic<u64> g_removed[kSourceCount]{};
inline std::atomic<u64> g_first_compiles{0};
inline std::atomic<u64> g_recompile_same{0};
inline std::atomic<u64> g_recompile_changed{0};
inline std::atomic<u64> g_recompile_same_ns{0};
inline std::atomic<u64> g_recompile_changed_ns{0};
// Recompiled with no executable write in between: arena retirement, tier
// withdrawal, a failed re-decode, a per-thread cache eviction, or another
// thread translating (or adopting from the memo) the same block.
inline std::atomic<u64> g_recompile_unwritten{0};
inline std::atomic<u64> g_recompile_unwritten_ns{0};
inline std::atomic<u64> g_last_ns{0};

// recompile_unwritten split by why (the previous compile of this address
// was on this thread or another) and by what the compile did.
enum Outcome : u32 { kEmitTier0, kEmitTier1, kMemoAdopt, kStoreHit, kOtherExit, kOutcomeCount };
inline std::atomic<u64> g_unw_count[2][kOutcomeCount]{};
inline std::atomic<u64> g_unw_ns[2][kOutcomeCount]{};
inline thread_local u32 t_last_reason = 0;
inline thread_local GuestAddr t_last_addr = 0;
inline thread_local u32 t_prev_outcome = kOutcomeCount;
// recompile_unwritten emit_t1, by the previous compile's outcome of the same
// address: tier 0 -> tier 1 is a tier-up, tier 1 -> tier 1 a duplicate.
inline std::atomic<u64> g_t1_by_prev[2][kOutcomeCount + 1]{};
inline std::atomic<u64> g_t1_by_prev_ns[2][kOutcomeCount + 1]{};
// Why the memo lookup before an emit missed (compile_adopt_memo).
enum MemoMiss : u32 {
    kMissNotProbed, kMissNoList, kMissNoSameBytes, kMissDead, kMissShape,
    kMissKeyPolicy, kMissKeyResidency, kMissKeyColdEager, kMissKeyEpoch,
    kMissKeyOther, kMemoMissCount
};
inline thread_local u32 t_memo_miss = kMissNotProbed;
// emit_t1 whose previous compile of the address was a store hit, by miss.
inline std::atomic<u64> g_store_t1_miss[2][kMemoMissCount]{};

struct HashBook {
    std::mutex mutex;
    struct Entry {
        u64 hash;
        bool invalidated;
        u64 tid;
        u32 outcome;
    };
    // addr -> last compile's hash, invalidation since then, compiling thread
    std::unordered_map<GuestAddr, Entry> map;
};
inline HashBook& book() {
    static HashBook* b = new HashBook();
    return *b;
}

inline const char* source_name(u32 s) {
    static const char* const names[kSourceCount] = {
        "store", "bulk", "protect", "flush", "decommit", "other"};
    return s < kSourceCount ? names[s] : "?";
}

inline u64 now_ns() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline void maybe_print() noexcept {
    const u64 now = now_ns();
    u64 last = g_last_ns.load(std::memory_order_relaxed);
    if (now - last < 2'000'000'000ull ||
        !g_last_ns.compare_exchange_strong(last, now)) {
        return;
    }
    char buf[512];
    int used = std::snprintf(buf, sizeof(buf), "[jit-inval] pid=%d", getpid());
    for (u32 s = 0; s < kSourceCount && used > 0 &&
                    used < static_cast<int>(sizeof(buf));
         ++s) {
        used += std::snprintf(buf + used, sizeof(buf) - static_cast<usize>(used),
                              " %s=%llu/%llu", source_name(s),
                              static_cast<unsigned long long>(g_events[s].load()),
                              static_cast<unsigned long long>(g_removed[s].load()));
    }
    std::fprintf(stderr,
                 "%s (events/blocks) first=%llu recompile_same=%llu (%.3fs) "
                 "recompile_changed=%llu (%.3fs) recompile_unwritten=%llu (%.3fs)\n",
                 buf, static_cast<unsigned long long>(g_first_compiles.load()),
                 static_cast<unsigned long long>(g_recompile_same.load()),
                 static_cast<double>(g_recompile_same_ns.load()) / 1e9,
                 static_cast<unsigned long long>(g_recompile_changed.load()),
                 static_cast<double>(g_recompile_changed_ns.load()) / 1e9,
                 static_cast<unsigned long long>(g_recompile_unwritten.load()),
                 static_cast<double>(g_recompile_unwritten_ns.load()) / 1e9);
    static const char* const outcome_names[kOutcomeCount] = {
        "emit_t0", "emit_t1", "memo", "store", "other"};
    for (u32 r = 0; r < 2; ++r) {
        char line[512];
        int at = std::snprintf(line, sizeof(line), "[jit-inval] pid=%d unwritten %s:",
                               getpid(), r == 0 ? "same-thread" : "other-thread");
        for (u32 o = 0; o < kOutcomeCount && at > 0 &&
                        at < static_cast<int>(sizeof(line)); ++o) {
            at += std::snprintf(line + at, sizeof(line) - static_cast<usize>(at),
                                " %s=%llu (%.3fs)", outcome_names[o],
                                static_cast<unsigned long long>(g_unw_count[r][o].load()),
                                static_cast<double>(g_unw_ns[r][o].load()) / 1e9);
        }
        std::fprintf(stderr, "%s\n", line);
    }
    static const char* const miss_names[kMemoMissCount] = {
        "not_probed", "no_list", "no_same_bytes", "dead", "shape",
        "key_ir_policy", "key_residency", "key_cold_eager", "key_epoch", "key_other"};
    for (u32 r = 0; r < 2; ++r) {
        char line[512];
        int at = std::snprintf(line, sizeof(line),
                               "[jit-inval] pid=%d unwritten %s store->emit_t1 memo miss:",
                               getpid(), r == 0 ? "same-thread" : "other-thread");
        for (u32 m = 0; m < kMemoMissCount && at > 0 &&
                        at < static_cast<int>(sizeof(line)); ++m) {
            at += std::snprintf(line + at, sizeof(line) - static_cast<usize>(at),
                                " %s=%llu", miss_names[m],
                                static_cast<unsigned long long>(g_store_t1_miss[r][m].load()));
        }
        std::fprintf(stderr, "%s\n", line);
    }
    static const char* const prev_names[kOutcomeCount + 1] = {
        "t0", "t1", "memo", "store", "other", "unknown"};
    for (u32 r = 0; r < 2; ++r) {
        char line[512];
        int at = std::snprintf(line, sizeof(line),
                               "[jit-inval] pid=%d unwritten %s emit_t1 by previous:",
                               getpid(), r == 0 ? "same-thread" : "other-thread");
        for (u32 o = 0; o <= kOutcomeCount && at > 0 &&
                        at < static_cast<int>(sizeof(line)); ++o) {
            at += std::snprintf(line + at, sizeof(line) - static_cast<usize>(at),
                                " %s=%llu (%.3fs)", prev_names[o],
                                static_cast<unsigned long long>(g_t1_by_prev[r][o].load()),
                                static_cast<double>(g_t1_by_prev_ns[r][o].load()) / 1e9);
        }
        std::fprintf(stderr, "%s\n", line);
    }
}

/// Called by the notifier around an observer call.
inline void note_event(usize size, usize removed) noexcept {
    if (!g_enabled) return;
    const Source s = exec_write_source::classify(size);
    g_events[s].fetch_add(1, std::memory_order_relaxed);
    g_removed[s].fetch_add(removed, std::memory_order_relaxed);
}

inline void note_removed(GuestAddr addr) noexcept {
    HashBook& b = book();
    std::lock_guard<std::mutex> lock(b.mutex);
    auto it = b.map.find(addr);
    if (it != b.map.end()) it->second.invalidated = true;
}

/// Returns a classification token for note_compile_done.
/// 0 = first compile, 1 = same-bytes recompile, 2 = changed-bytes recompile,
/// 3 = recompile without an intervening invalidation (eviction/thread).
inline int note_compile(GuestAddr addr, u64 hash) noexcept {
    HashBook& b = book();
    std::lock_guard<std::mutex> lock(b.mutex);
    u64 tid = 0;
    pthread_threadid_np(nullptr, &tid);
    t_last_addr = addr;
    t_memo_miss = kMissNotProbed;
    auto [it, inserted] =
        b.map.try_emplace(addr, HashBook::Entry{hash, false, tid, kOutcomeCount});
    if (inserted) {
        t_prev_outcome = kOutcomeCount;
        return 0;
    }
    t_prev_outcome = it->second.outcome;
    const bool was_invalidated = it->second.invalidated;
    const bool same = it->second.hash == hash;
    t_last_reason = it->second.tid == tid ? 0u : 1u;
    it->second = {hash, false, tid, kOutcomeCount};
    if (!was_invalidated) return 3;
    return same ? 1 : 2;
}

inline void note_compile_done(int cls, u64 ns, u32 outcome) noexcept {
    if (cls == 3 && outcome < kOutcomeCount) {
        g_unw_count[t_last_reason][outcome].fetch_add(1, std::memory_order_relaxed);
        g_unw_ns[t_last_reason][outcome].fetch_add(ns, std::memory_order_relaxed);
        if (outcome == kEmitTier1 && t_prev_outcome == kStoreHit && t_memo_miss < kMemoMissCount) {
            g_store_t1_miss[t_last_reason][t_memo_miss].fetch_add(1, std::memory_order_relaxed);
        }
        if (outcome == kEmitTier1) {
            const u32 prev = t_prev_outcome <= kOutcomeCount ? t_prev_outcome : kOutcomeCount;
            g_t1_by_prev[t_last_reason][prev].fetch_add(1, std::memory_order_relaxed);
            g_t1_by_prev_ns[t_last_reason][prev].fetch_add(ns, std::memory_order_relaxed);
        }
    }
    {
        HashBook& b = book();
        std::lock_guard<std::mutex> lock(b.mutex);
        auto it = b.map.find(t_last_addr);
        if (it != b.map.end()) it->second.outcome = outcome;
    }
    switch (cls) {
        case 0: g_first_compiles.fetch_add(1, std::memory_order_relaxed); break;
        case 1:
            g_recompile_same.fetch_add(1, std::memory_order_relaxed);
            g_recompile_same_ns.fetch_add(ns, std::memory_order_relaxed);
            break;
        case 2:
            g_recompile_changed.fetch_add(1, std::memory_order_relaxed);
            g_recompile_changed_ns.fetch_add(ns, std::memory_order_relaxed);
            break;
        case 3:
            g_recompile_unwritten.fetch_add(1, std::memory_order_relaxed);
            g_recompile_unwritten_ns.fetch_add(ns, std::memory_order_relaxed);
            break;
        default: break;
    }
    maybe_print();
}

}  // namespace vitreo::cpu::jit::inval_stats
