// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file present_pacing.hpp
/// @brief What a frontend tells the backend about a Present's frame throttle.
///
/// Learn, IDXGIDevice1::SetMaximumFrameLatency: "the number of frames that
/// the system is allowed to queue for rendering", 1-16, default 3 (0 resets
/// it to the default). A Present waits once that many frames are queued and
/// not yet retired. The backend's frame throttle uses that value instead of
/// a fixed one.
///
/// While a Present waits in that throttle, other threads may use the device:
/// Learn, Introduction to Multithreading in Direct3D 11, keeps the immediate
/// context single-threaded and the device free-threaded. Without
/// ID3D11Multithread protection nothing makes a Present exclude them for the
/// length of the wait. A frontend whose API locks would otherwise stall
/// those threads installs a ScopedPresentWaitUnlock around the Present: the
/// backend calls release() before it blocks and reacquire() before it
/// returns, never while holding its own locks.

#include <vitreo/types.hpp>

#include <atomic>

namespace vitreo::graphics {

inline constexpr u32 kDefaultFrameLatency = 3;
inline constexpr u32 kMaxFrameLatency = 16;

/// The frame latency the next Present throttles to (1..16).
inline std::atomic<u32> g_present_frame_latency{kDefaultFrameLatency};

/// Set it from the API value: 0 is the default, values above 16 clamp.
inline void set_present_frame_latency(u32 latency) noexcept {
    if (latency == 0) latency = kDefaultFrameLatency;
    if (latency > kMaxFrameLatency) latency = kMaxFrameLatency;
    g_present_frame_latency.store(latency, std::memory_order_relaxed);
}

struct PresentWaitUnlock {
    void (*release)(void* context);
    void (*reacquire)(void* context);
    void* context;
};

/// This thread's unlock hook for a blocking Present wait (null: none).
inline thread_local const PresentWaitUnlock* t_present_wait_unlock = nullptr;

class ScopedPresentWaitUnlock {
public:
    explicit ScopedPresentWaitUnlock(const PresentWaitUnlock* unlock) noexcept
        : m_previous(t_present_wait_unlock) {
        t_present_wait_unlock = unlock;
    }
    ~ScopedPresentWaitUnlock() { t_present_wait_unlock = m_previous; }
    ScopedPresentWaitUnlock(const ScopedPresentWaitUnlock&) = delete;
    ScopedPresentWaitUnlock& operator=(const ScopedPresentWaitUnlock&) = delete;

private:
    const PresentWaitUnlock* m_previous;
};

}  // namespace vitreo::graphics
