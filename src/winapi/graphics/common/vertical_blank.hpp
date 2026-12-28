// SPDX-License-Identifier: LGPL-2.1-only
/// @file vertical_blank.hpp
/// @brief The display's vertical blank as a clock: the waits programs pace
///        their frames with (IDXGIOutput::WaitForVBlank, DwmFlush).

#pragma once

#include "ipc/window_activity.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"

#include <chrono>
#include <cmath>
#include <thread>

namespace vitreo::winapi::display_clock {

/// The least time between two blanks a process behind a game waits for.
///
/// The waits promise a vertical blank, not the very next one: a thread that is
/// not scheduled in time misses blanks. A page nobody can see draws a frame
/// for each blank it hears of. Behind a full-screen game, on 240 Hz
/// displays, such pages used two processor cores and 3% of the game's frames.
inline constexpr std::chrono::milliseconds kBehindGameInterval{100};
/// And while nobody can be waiting for the frame either
/// (ThreadManager::draws_for_nobody).
inline constexpr std::chrono::milliseconds kUnwatchedInterval{500};

/// How long from @p now, counted from the clock's epoch, until the blank a
/// waiter is woken at. @p refresh_hz that is no rate counts as 60.
[[nodiscard]] inline std::chrono::nanoseconds until_vertical_blank(
    std::chrono::nanoseconds now, double refresh_hz,
    ipc::WindowActivity activity, bool for_nobody = false) {
    const double hz =
        std::isfinite(refresh_hz) && refresh_hz > 0.0 ? refresh_hz : 60.0;
    const std::chrono::nanoseconds period{
        static_cast<i64>(1'000'000'000.0 / hz)};
    const auto next = period - now % period;
    if (activity != ipc::WindowActivity::Background) return next;
    const std::chrono::nanoseconds least =
        for_nobody ? kUnwatchedInterval : kBehindGameInterval;
    if (next >= least) return next;
    const auto skipped = (least - next + period - std::chrono::nanoseconds{1}) / period;
    return next + skipped * period;
}

/// Blocks until the vertical blank of a display running at @p refresh_hz.
inline void wait_for_vertical_blank(double refresh_hz) {
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    std::this_thread::sleep_for(until_vertical_blank(
        now, refresh_hz, ThreadManager::window_activity(),
        ThreadManager::draws_for_nobody()));
}

} // namespace vitreo::winapi::display_clock
