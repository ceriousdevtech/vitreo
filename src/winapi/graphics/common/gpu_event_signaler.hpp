// SPDX-License-Identifier: LGPL-2.1-only
/// @file gpu_event_signaler.hpp
/// @brief Signal a guest event when GPU work completes.
///
/// ID3D11Fence / ID3D12Fence::SetEventOnCompletion and
/// ID3D11DeviceContext3::Flush1 take a Win32 event handle that the runtime must
/// set once the GPU reaches a point. The graphics backends report completion
/// (a fence's completed value, a submission's GpuCompletion) but know nothing
/// of guest handles, and the frontends know nothing of the kernel object
/// manager. This is the bridge: the process wires one function that sets a
/// guest event, and the frontends ask for it to be called at the right time.
///
/// Fence requests are observed by one background thread, started on first
/// use, that sleeps on a wake word while nothing is ready. A fence request
/// asks the fence to wake it (BackendFence::notify_at) when the value is
/// reached, and its event is set at once (Learn, SetEventOnCompletion: the
/// event is set when the fence reaches the value).
///
/// Submission completions (signal_after, run_after) run on a second thread,
/// in request order, each waited for before the next: a later submission
/// can wait on what an earlier action signals. They never hold up a fence
/// request. Actions of work the shared GPU stream does not order
/// (Order::Independent) have a third thread: behind the others they would
/// wait for that stream. With one thread for all of them, an event whose
/// fence is already reached would wait for the whole frame a pending Present
/// completion stands for (measured: median 1.1 ms, p90 5.4 ms from the
/// fence's notification to the event; Windows wakes the waiter within
/// ~0.3 ms, oracle dxgi_latency_waitable_probe).
/// Without a wired function the frontends must keep refusing -- an S_OK on an
/// event that never fires hangs the guest with no diagnostic.

#pragma once

#include <vitreo/common.hpp>

#include "winapi/graphics/common/gpu_fence_wait.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace vitreo::graphics {
class BackendFence;
class GpuCompletion;
}  // namespace vitreo::graphics

namespace vitreo::winapi::inline graphics {

class GpuEventSignaler {
public:
    using SignalFn = std::function<void(u64 event_handle)>;

    static GpuEventSignaler& instance();

    /// Wired once by the process (sets a guest event object).
    void set_signal_function(SignalFn fn);
    [[nodiscard]] bool available() const;

    /// Set @p event now.
    void signal_now(u64 event_handle);
    /// Set @p event once @p fence's completed value reaches @p value. The
    /// fence must outlive the request or be passed to cancel() first.
    void signal_when(const ::vitreo::graphics::BackendFence* fence, u64 value,
                     u64 event_handle);
    /// Set @p event once all (@p all) or any of @p fences reach their value
    /// (ID3D12Device1::SetEventOnMultipleFenceCompletion). One set, however
    /// many fences complete. Each fence must outlive the request or be
    /// passed to cancel() first, which drops the whole request.
    void signal_when_fences(
        std::vector<std::pair<const ::vitreo::graphics::BackendFence*, u64>> fences,
        bool all, u64 event_handle);
    /// Set @p event once @p completion finishes (null means: already done).
    void signal_after(std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
                      u64 event_handle);
    /// Which other actions one follows: all requested before it, or only
    /// those before it that are Independent too.
    enum class Order : u8 { Requests, Independent };
    /// Run @p action on the signaler thread once @p completion finishes
    /// (null means: already done, so run it now). For the kernel objects
    /// that are not events, such as DXGI's frame-latency semaphore.
    void run_after(std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
                   std::function<void()> action, Order order = Order::Requests);
    /// Drop every pending request on @p fence (it is being destroyed). Windows
    /// never sets those events either: the fence that would have is gone.
    void cancel(const ::vitreo::graphics::BackendFence* fence);
    /// Move every pending request on @p from to @p to (a frontend replaced
    /// the fence's timeline: ID3D12Fence::Signal to a lower value).
    void rebind(const ::vitreo::graphics::BackendFence* from,
                const ::vitreo::graphics::BackendFence* to);

    /// Requests not yet satisfied; for tests.
    [[nodiscard]] usize pending() const;

    ~GpuEventSignaler();

private:
    GpuEventSignaler() = default;
    void ensure_thread_locked();
    /// Have @p fence wake the signaler thread once it reaches @p value.
    /// Called without m_mutex: the fence may notify on this thread.
    void arm(const ::vitreo::graphics::BackendFence* fence, u64 value);
    void run();

    struct Request {
        const ::vitreo::graphics::BackendFence* fence{nullptr};
        u64 value{0};
        std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
        u64 event_handle{0};
        std::function<void()> action;
        /// signal_when_fences: the fences and whether all must complete.
        std::vector<std::pair<const ::vitreo::graphics::BackendFence*, u64>> fences;
        bool all{false};
        [[nodiscard]] bool fences_done() const;
    };
    /// Submission completions one thread waits for, oldest first; the front
    /// stays queued (and counted by pending()) until its action or event has
    /// run.
    struct CompletionLane {
        std::deque<Request> requests;
        std::condition_variable cv;
        std::thread thread;
    };
    void add_completion(CompletionLane& lane, Request request);
    void run_completions(CompletionLane& lane);

    mutable std::mutex m_mutex;
    /// Bumped by every new request, rebind, stop and fence notification.
    /// Shared with the notifications, which may fire after this is gone.
    const std::shared_ptr<FenceWakeWord> m_word{
        std::make_shared<FenceWakeWord>()};
    SignalFn m_signal;
    std::vector<Request> m_pending;
    CompletionLane m_completions;
    CompletionLane m_independent_completions;
    std::thread m_thread;
    bool m_stop{false};
};

}  // namespace vitreo::winapi::graphics
