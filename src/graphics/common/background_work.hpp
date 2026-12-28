// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file background_work.hpp
/// @brief Work a thread that creates shaders does not wait for: writing
///        translations to disk and packing what pipelines keep of them.
///
/// One thread of utility priority does it, all waiting stores before the
/// next pack. What may wait is bounded by its bytes, for each kind by
/// itself; a caller that is refused does the work, or a quicker form of it,
/// on its own thread.

#include <vitreo/common.hpp>

#include <functional>

namespace vitreo::graphics {

enum class BackgroundWork : u8 {
    Store,  ///< a file another start of the program profits from
    Pack,   ///< memory only; dropped when the process ends
};

/// Queues @p work, which keeps @p bytes in memory until it has run. False:
/// too much waits already, nothing was queued.
[[nodiscard]] bool run_in_background(BackgroundWork kind, usize bytes,
                                     std::function<void()> work);
/// Waits until everything queued before the call has run.
void finish_background_work();
/// The bytes the queued and running work of @p kind keeps.
[[nodiscard]] usize background_bytes(BackgroundWork kind);
/// What may wait of @p kind; returns the old bound.
usize set_background_limit_for_test(BackgroundWork kind, usize bytes);

}  // namespace vitreo::graphics
