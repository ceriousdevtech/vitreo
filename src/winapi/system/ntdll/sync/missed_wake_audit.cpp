// SPDX-License-Identifier: LGPL-2.1-only

/// @file missed_wake_audit.cpp
/// @brief Counters and the once-per-role log of VITREO_MISSED_WAKE_AUDIT.

#include "missed_wake_audit.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <pthread.h>

namespace vitreo::winapi::inline ntdll {

namespace {

std::array<std::atomic<u64>, kMissedWakeSourceCount> g_missed_wake_counts{};
// One bit per (source, role): source * 4 + host_main * 2 + primary.
std::atomic<u32> g_missed_wake_logged{0};

const char* source_name(u32 index) noexcept {
    static constexpr const char* kNames[kMissedWakeSourceCount] = {
        "posted-message", "sent-message", "input", "WM_PAINT", "WM_TIMER",
        "native-action", "waited-handle",
    };
    return index < kMissedWakeSourceCount ? kNames[index] : "?";
}

} // namespace

void note_missed_wakes(u32 sources, const char* site, u32 tid,
                       bool primary_thread, WakeGeneration generation,
                       u32 cap_ms) {
    const char* const generation_name =
        generation == WakeGeneration::Moved       ? "moved"
        : generation == WakeGeneration::Unchanged ? "unchanged"
                                                  : "untracked";
    const bool host_main = pthread_main_np() != 0;
    for (u32 index = 0; index < kMissedWakeSourceCount; ++index) {
        if ((sources & (1u << index)) == 0) continue;
        g_missed_wake_counts[index].fetch_add(1, std::memory_order_relaxed);
        const u32 role_bit = 1u << (index * 4u + (host_main ? 2u : 0u) +
                                    (primary_thread ? 1u : 0u));
        if ((g_missed_wake_logged.fetch_or(role_bit, std::memory_order_relaxed) &
             role_bit) != 0) {
            continue;
        }
        std::fprintf(stderr,
                     "[vitreo] missed-wake source=%s site=%s tid=%u "
                     "thread=%s primary=%d generation=%s cap=%ums\n",
                     source_name(index), site, tid,
                     host_main ? "host-main" : "guest-worker",
                     primary_thread ? 1 : 0, generation_name, cap_ms);
    }
}

u64 missed_wake_count(MissedWakeSource source) noexcept {
    const auto index = static_cast<u32>(source);
    if (index >= kMissedWakeSourceCount) return 0;
    return g_missed_wake_counts[index].load(std::memory_order_relaxed);
}

void reset_missed_wake_counts() noexcept {
    for (auto& count : g_missed_wake_counts) {
        count.store(0, std::memory_order_relaxed);
    }
    g_missed_wake_logged.store(0, std::memory_order_relaxed);
}

} // namespace vitreo::winapi::ntdll
