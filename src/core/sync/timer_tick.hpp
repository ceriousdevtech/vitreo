// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file timer_tick.hpp
/// @brief The clock tick the timeouts of this process end on.
///
/// Windows ends a timeout on a clock tick, every 1/64 s unless the process
/// has asked for more (timeBeginPeriod). Vitreo ends each one on time, except
/// while the process gets no more than the system's resolution: then on the
/// tick, never before the deadline. winapi/common/timer_resolution.hpp decides
/// when that is.

#include <atomic>
#include <chrono>
#include <cstdint>

namespace vitreo {

/// Windows' default timer resolution, 15.625 ms.
inline constexpr std::chrono::nanoseconds kSystemTimerTick{15'625'000};

/// In nanoseconds; 0 = every timeout ends on time.
inline constinit std::atomic<std::int64_t> g_timer_tick_ns{0};

/// When a timeout with this deadline ends. The ticks are the same for every
/// process on the machine, so programs that wait for one wake together.
[[nodiscard]] inline std::chrono::steady_clock::time_point end_on_timer_tick(
    std::chrono::steady_clock::time_point deadline) noexcept {
    const std::int64_t tick = g_timer_tick_ns.load(std::memory_order_relaxed);
    if (tick == 0) [[likely]] return deadline;
    using Clock = std::chrono::steady_clock;
    const auto at = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        deadline.time_since_epoch()).count();
    if (at <= 0 || at > INT64_MAX - tick) return deadline;
    return Clock::time_point(std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds((at + tick - 1) / tick * tick)));
}

}  // namespace vitreo
