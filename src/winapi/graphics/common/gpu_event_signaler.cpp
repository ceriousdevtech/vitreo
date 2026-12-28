// SPDX-License-Identifier: LGPL-2.1-only
/// @file gpu_event_signaler.cpp

#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "winapi/graphics/common/frame_thread.hpp"
#include "core/sync/wait_attrib.hpp"
#include <pthread.h>

#include "graphics/contracts/backend_device.hpp"

namespace vitreo::winapi::inline graphics {

GpuEventSignaler& GpuEventSignaler::instance() {
    static GpuEventSignaler signaler;
    return signaler;
}

GpuEventSignaler::~GpuEventSignaler() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
    }
    m_word->wake();
    if (m_thread.joinable()) m_thread.join();
    for (CompletionLane* lane : {&m_completions, &m_independent_completions}) {
        lane->cv.notify_all();
        if (lane->thread.joinable()) lane->thread.join();
    }
}

void GpuEventSignaler::set_signal_function(SignalFn fn) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_signal = std::move(fn);
}

bool GpuEventSignaler::available() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<bool>(m_signal);
}

void GpuEventSignaler::signal_now(u64 event_handle) {
    SignalFn signal;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        signal = m_signal;
    }
    if (signal && event_handle != 0) {
        const ntsync::wait_attrib::RoleScope role(ntsync::wait_attrib::Role::GpuFenceEvent);
        signal(event_handle);
    }
}

void GpuEventSignaler::arm(const ::vitreo::graphics::BackendFence* fence, u64 value) {
    // A fence that cannot notify leaves its request pending, as a fence that
    // never reaches the value does.
    (void)wake_at(*fence, value, m_word);
}

void GpuEventSignaler::signal_when(const ::vitreo::graphics::BackendFence* fence,
                                   u64 value, u64 event_handle) {
    if (fence == nullptr || event_handle == 0) return;
    if (fence->completed_value() >= value) {
        signal_now(event_handle);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pending.push_back({fence, value, nullptr, event_handle});
        ensure_thread_locked();
    }
    arm(fence, value);
    m_word->wake();
}

bool GpuEventSignaler::Request::fences_done() const {
    usize reached = 0;
    for (const auto& [fence, value] : fences) {
        if (fence->completed_value() >= value) ++reached;
    }
    return all ? reached == fences.size() : reached != 0;
}

void GpuEventSignaler::signal_when_fences(
    std::vector<std::pair<const ::vitreo::graphics::BackendFence*, u64>> fences,
    bool all, u64 event_handle) {
    if (event_handle == 0 || fences.empty()) return;
    Request request{};
    request.event_handle = event_handle;
    request.fences = std::move(fences);
    request.all = all;
    if (request.fences_done()) {
        signal_now(event_handle);
        return;
    }
    const auto watched = request.fences;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pending.push_back(std::move(request));
        ensure_thread_locked();
    }
    for (const auto& [fence, value] : watched) arm(fence, value);
    m_word->wake();
}

void GpuEventSignaler::signal_after(
    std::shared_ptr<::vitreo::graphics::GpuCompletion> completion, u64 event_handle) {
    if (event_handle == 0) return;
    if (!completion) {
        signal_now(event_handle);
        return;
    }
    add_completion(m_completions, {nullptr, 0, std::move(completion), event_handle});
}

void GpuEventSignaler::run_after(
    std::shared_ptr<::vitreo::graphics::GpuCompletion> completion,
    std::function<void()> action, Order order) {
    if (!action) return;
    if (!completion) {
        action();
        return;
    }
    add_completion(order == Order::Independent ? m_independent_completions : m_completions,
                   {nullptr, 0, std::move(completion), 0, std::move(action)});
}

void GpuEventSignaler::add_completion(CompletionLane& lane, Request request) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        lane.requests.push_back(std::move(request));
        if (!lane.thread.joinable()) lane.thread = std::thread([this, &lane] { run_completions(lane); });
    }
    lane.cv.notify_one();
}

void GpuEventSignaler::cancel(const ::vitreo::graphics::BackendFence* fence) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_pending, [fence](const Request& r) {
        if (r.fence == fence) return true;
        for (const auto& entry : r.fences) {
            if (entry.first == fence) return true;
        }
        return false;
    });
}

void GpuEventSignaler::rebind(const ::vitreo::graphics::BackendFence* from,
                              const ::vitreo::graphics::BackendFence* to) {
    // The new timeline knows nothing of the old one's notifications: each
    // moved request is armed on it again.
    std::vector<u64> values;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (Request& r : m_pending) {
            if (r.fence == from) {
                r.fence = to;
                values.push_back(r.value);
            }
            for (auto& entry : r.fences) {
                if (entry.first == from) {
                    entry.first = to;
                    values.push_back(entry.second);
                }
            }
        }
    }
    for (const u64 value : values) arm(to, value);
    m_word->wake();
}

usize GpuEventSignaler::pending() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pending.size() + m_completions.requests.size() +
           m_independent_completions.requests.size();
}

void GpuEventSignaler::ensure_thread_locked() {
    if (m_thread.joinable()) return;
    m_thread = std::thread([this] { run(); });
}

void GpuEventSignaler::run_completions(CompletionLane& lane) {
    run_ahead_of_guest_threads("vitreo-gpu-completion");
    for (;;) {
        std::shared_ptr<::vitreo::graphics::GpuCompletion> completion;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            lane.cv.wait(lock, [&] { return m_stop || !lane.requests.empty(); });
            if (m_stop) return;
            completion = lane.requests.front().completion;
        }
        // Outside the lock: new requests keep arriving behind this one.
        (void)completion->wait();
        std::function<void()> action;
        u64 event_handle = 0;
        SignalFn signal;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            Request& done = lane.requests.front();
            action = std::move(done.action);
            event_handle = done.event_handle;
            signal = m_signal;
            lane.requests.pop_front();
        }
        if (action) {
            action();
        } else if (signal) {
            const ntsync::wait_attrib::RoleScope role(ntsync::wait_attrib::Role::GpuFenceEvent);
            signal(event_handle);
        }
    }
}

void GpuEventSignaler::run() {
    run_ahead_of_guest_threads("vitreo-gpu-event");
    for (;;) {
        // Read before the scan: anything that changes after it bumps the
        // word, so the park below returns at once instead of missing it.
        const u32 seen = m_word->load();
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_stop) return;
        // Collect what is ready without holding the lock across a wait.
        std::vector<u64> ready;
        for (auto it = m_pending.begin(); it != m_pending.end();) {
            if (!it->fences.empty()) {
                if (it->fences_done()) {
                    ready.push_back(it->event_handle);
                    it = m_pending.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            if (it->fence != nullptr) {
                if (it->fence->completed_value() >= it->value) {
                    ready.push_back(it->event_handle);
                    it = m_pending.erase(it);
                    continue;
                }
                ++it;
                continue;
            }
            ++it;
        }
        SignalFn signal = m_signal;
        lock.unlock();
        if (signal) {
            const ntsync::wait_attrib::RoleScope role(ntsync::wait_attrib::Role::GpuFenceEvent);
            for (const u64 handle : ready) signal(handle);
        }
        // Outstanding fence requests are woken by their notifications.
        if (ready.empty()) m_word->wait(seen);
    }
}

}  // namespace vitreo::winapi::graphics
