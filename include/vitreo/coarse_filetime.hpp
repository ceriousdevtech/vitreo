#pragma once

#include "vitreo/filetime.hpp"

#include <atomic>

namespace vitreo {

/// The guest clock's snapshot period. Outside a guest runtime, use the
/// same period to derive a coarse FILETIME directly from the host clock.
inline constexpr auto kCoarseFiletimePeriod = std::chrono::milliseconds(4);

namespace detail {

inline constinit std::atomic<u64> g_coarse_filetime{0};
inline constexpr u64 kCoarseFiletimePublishing = 1;

}  // namespace detail

/// Return the snapshot also written to KUSER_SHARED_DATA.SystemTime.
[[nodiscard]] inline u64 filetime_now_tick() noexcept {
    auto& published = detail::g_coarse_filetime;
    u64 snapshot = published.load(std::memory_order_acquire);
    while (snapshot == detail::kCoarseFiletimePublishing) {
        published.wait(snapshot, std::memory_order_relaxed);
        snapshot = published.load(std::memory_order_acquire);
    }
    if (snapshot != 0) return snapshot;

    constexpr u64 period_ticks =
        kCoarseFiletimePeriod.count() * (kFiletimeTicksPerSecond / 1000);
    const u64 now = filetime_now_system_clock();
    return now - now % period_ticks;
}

/// Publish one sample in the guest page and to host-side readers. The
/// caller serializes publishers and manages the page's lifetime.
template <typename WritePage>
inline void publish_coarse_filetime(WritePage write_page) noexcept {
    const u64 snapshot = filetime_now_system_clock();
    auto& published = detail::g_coarse_filetime;
    published.exchange(detail::kCoarseFiletimePublishing, std::memory_order_acq_rel);
    write_page(snapshot);
    published.store(snapshot, std::memory_order_release);
    published.notify_all();
}

/// Restore the host clock fallback after the guest page is torn down.
inline void clear_coarse_filetime() noexcept {
    detail::g_coarse_filetime.store(0, std::memory_order_release);
}

}  // namespace vitreo
