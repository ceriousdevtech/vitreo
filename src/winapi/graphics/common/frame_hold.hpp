// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_hold.hpp
/// @brief Holds a guest's Present call back to the user's frame rate limit.

#pragma once

#include "graphics/common/frame_limit.hpp"
#include "winapi/common/timer_resolution.hpp"

namespace vitreo::winapi {

/// Suspend the calling guest thread until a frame on @p chain may be shown.
/// Called on entry to Present, before the frame is queued, so that the frames
/// reach the screen evenly spaced. The caller holds no frontend lock. Learn
/// (IDXGISwapChain::Present, vkQueuePresentKHR's FIFO queue): a Present may
/// block its caller, as it does at the display's own rate.
inline void hold_frame_to_limit(u64 chain) {
    if (::vitreo::graphics::frame_rate_limit() == 0) return;
    if (const auto release = ::vitreo::graphics::frame_release_time(
            chain, std::chrono::steady_clock::now())) {
        sleep_until_deadline(*release);
    }
}

}  // namespace vitreo::winapi
