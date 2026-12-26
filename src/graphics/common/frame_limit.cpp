// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_limit.cpp
/// @brief Implementation of the frame rate limit. See frame_limit.hpp.

#include "graphics/common/frame_limit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

namespace vitreo::graphics {

namespace {

using Clock = std::chrono::steady_clock;

struct ChainPace {
    u64 chain = 0;
    Clock::time_point released{};  // when its latest frame was let go
};

std::atomic<u32> g_limit{0};
std::mutex g_pace_mutex;
std::array<ChainPace, 16> g_pace{};

}  // namespace

void set_frame_rate_limit(u32 fps) noexcept {
    g_limit.store(fps, std::memory_order_relaxed);
}

u32 frame_rate_limit() noexcept {
    return g_limit.load(std::memory_order_relaxed);
}

std::optional<Clock::time_point> frame_release_time(u64 chain,
                                                    Clock::time_point now) noexcept {
    const u32 limit = frame_rate_limit();
    if (limit == 0) return std::nullopt;
    const Clock::duration period = std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds(1000000000ull / limit));
    std::lock_guard lock(g_pace_mutex);
    auto pace = std::ranges::find(g_pace, chain, &ChainPace::chain);
    if (pace == g_pace.end()) {
        // The chain that has been quiet the longest gives up its place.
        pace = std::ranges::min_element(g_pace, {}, &ChainPace::released);
        *pace = {chain, now};
        return std::nullopt;
    }
    const Clock::time_point due = pace->released + period;
    if (now >= due) {
        pace->released = std::max(due, now - period / 4);
        return std::nullopt;
    }
    pace->released = due;
    return due;
}

}  // namespace vitreo::graphics
