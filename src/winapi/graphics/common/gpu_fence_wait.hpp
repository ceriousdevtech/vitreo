// SPDX-License-Identifier: LGPL-2.1-only
/// @file gpu_fence_wait.hpp
/// @brief Blocking CPU waits on backend fence timelines, with no timeout.
///
/// ID3D11Fence / ID3D12Fence::SetEventOnCompletion and
/// ID3D12Device1::SetEventOnMultipleFenceCompletion with a NULL event "will
/// not return until the specified fence value(s) have been reached" (Learn).
/// A waiter parks on a 32-bit wake word. Everything that can change the
/// answer bumps the word and wakes it: the backend's notification
/// (BackendFence::notify_at), a frontend replacing the timeline, device
/// removal, and TerminateThread of the waiter. After each wake the waiter
/// re-checks the condition against the current timeline.

#pragma once

#include <vitreo/common.hpp>

#include <atomic>
#include <memory>

namespace vitreo::graphics {
class BackendFence;
}  // namespace vitreo::graphics

namespace vitreo::winapi::inline graphics {

/// The word a blocking fence wait parks on. Load it, check the condition,
/// then wait(seen): a wake between the load and the wait is never lost.
class FenceWakeWord {
public:
    [[nodiscard]] u32 load() const noexcept {
        return m_value.load(std::memory_order_seq_cst);
    }
    /// Change the word and wake every thread parked on it.
    void wake() noexcept;
    /// Park while the word still reads @p seen (returns spuriously too).
    void wait(u32 seen) noexcept;

private:
    std::atomic<u32> m_value{0};
};

/// Ask @p fence to wake @p word once it reaches @p value. The registration
/// owns a reference to the word, so it may fire after the waiter has gone.
[[nodiscard]] bool wake_at(const ::vitreo::graphics::BackendFence& fence, u64 value,
                           const std::shared_ptr<FenceWakeWord>& word);

/// The calling thread's blocking fence wait, registered for its lifetime so
/// a TerminateThread of the thread wakes it (cancel_fence_waits_for_thread):
/// the thread will never run guest code again, and nothing may keep its host
/// thread parked.
class FenceWaitScope {
public:
    explicit FenceWaitScope(FenceWakeWord& word);
    ~FenceWaitScope();
    FenceWaitScope(const FenceWaitScope&) = delete;
    FenceWaitScope& operator=(const FenceWaitScope&) = delete;

    /// TerminateThread targeted the calling thread: the wait must end.
    [[nodiscard]] bool terminating() const noexcept;

private:
    FenceWakeWord& m_word;
    u32 m_thread_id{0};
};

/// TerminateThread / thread exit: wake every blocking fence wait of
/// @p thread_id so it sees the termination and returns.
void cancel_fence_waits_for_thread(u32 thread_id);

/// Block until @p fence reaches @p value, with no timeout. The caller has
/// submitted the work that signals it and dropped every lock that work
/// needs. False only when the thread is being terminated or the fence cannot
/// notify (an invalid fence).
[[nodiscard]] bool wait_for_fence_value(const ::vitreo::graphics::BackendFence& fence,
                                        u64 value);

}  // namespace vitreo::winapi::graphics
