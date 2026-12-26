// SPDX-License-Identifier: LGPL-2.1-only

/// @file frame_limit.hpp
/// @brief The user's frame rate limit, for every graphics API.
///
/// Windows graphics drivers offer the same setting ("Max Frame Rate"): a
/// program that renders faster is held back in its Present call. Frames then
/// come at an even pace, and a machine that would heat up until it has to
/// lower its clocks does less work per second and can keep the rate.
///
/// The limit is off unless the user sets one (View > Frame Rate Limit). Direct3D
/// 9 to 12, Vulkan and OpenGL programs are held to it; DirectDraw ones are not.

#pragma once

#include <vitreo/common.hpp>

#include <chrono>
#include <optional>

namespace vitreo::graphics {

/// Limit every swap chain of this process to @p fps frames a second; 0: none.
void set_frame_rate_limit(u32 fps) noexcept;
[[nodiscard]] u32 frame_rate_limit() noexcept;

/// The guest presented a frame on @p chain at @p now. Returns when that call
/// may return, or nothing when it need not wait. The caller waits with no
/// lock held that another guest thread's rendering needs.
///
/// Frames are timed from each other, not from the call: a wait that ends a
/// little late does not push every later frame back. A frame that took longer
/// than its share is made up by at most a quarter of a frame, so a pause is
/// not followed by a burst.
[[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
frame_release_time(u64 chain, std::chrono::steady_clock::time_point now) noexcept;

}  // namespace vitreo::graphics
