// SPDX-License-Identifier: LGPL-2.1-only
/// @file peer_win_events.cpp
/// @brief WinEvents between the processes of one desktop.

#include "winapi/user32/hooks/peer_win_events.hpp"

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/user32/messages/message_time.hpp"
#include "windowing/model/window_types.hpp"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <dispatch/dispatch.h>
#include <unistd.h>

namespace vitreo::winapi::inline user32 {

namespace {

constexpr u32 EVENT_OBJECT_CREATE = 0x8000u;
constexpr u32 EVENT_OBJECT_DESTROY = 0x8001u;
constexpr u32 EVENT_OBJECT_SHOW = 0x8002u;
constexpr u32 EVENT_OBJECT_HIDE = 0x8003u;
constexpr i32 OBJID_WINDOW = 0;

struct Outbox {
    dispatch_queue_t queue = dispatch_queue_create(
        "dev.vitreo.win-events",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    std::atomic<u32> waiting{0};
    ~Outbox() { dispatch_release(queue); }
};

} // namespace

void send_peer_win_event(u32 host_pid, const ipc::RemoteWinEvent& event) {
    // A suspended or stuck peer takes nothing: bound what waits for it.
    constexpr u32 kMaxWaiting = 10000;
    static std::mutex mutex;
    static auto* outboxes = new std::unordered_map<u32, std::shared_ptr<Outbox>>();
    std::shared_ptr<Outbox> outbox;
    {
        std::lock_guard lock(mutex);
        auto& slot = (*outboxes)[host_pid];
        if (!slot) slot = std::make_shared<Outbox>();
        outbox = slot;
    }
    if (outbox->waiting.fetch_add(1, std::memory_order_relaxed) >= kMaxWaiting) {
        outbox->waiting.fetch_sub(1, std::memory_order_relaxed);
        return;
    }
    const ipc::RemoteWinEvent copy = event;  // a block captures a reference as one
    dispatch_async(outbox->queue, ^{
      (void)ipc::remote_win_event(static_cast<pid_t>(host_pid), copy);
      outbox->waiting.fetch_sub(1, std::memory_order_relaxed);
    });
}

// Everything below runs on `queue`.
struct PeerWindowWatch::State {
    struct Window {
        u32 host_pid{0}, process_id{0}, thread_id{0};
        bool visible{false};
    };
    Raise raise;
    dispatch_queue_t queue = dispatch_queue_create(
        "dev.vitreo.peer-windows",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    std::unordered_map<u32, Window> windows;
    std::unordered_map<u32, dispatch_source_t> processes;  // by host pid
    bool stopped{false};

    void add(u32 hwnd, const Window& window) {
        if (window.host_pid == 0 || window.host_pid == static_cast<u32>(::getpid())) return;
        windows[hwnd] = window;
        auto& source = processes[window.host_pid];
        if (source != nullptr) return;
        source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, window.host_pid,
                                        DISPATCH_PROC_EXIT, queue);
        if (source == nullptr) return;
        const u32 host_pid = window.host_pid;
        dispatch_source_set_event_handler(source, ^{ ended(host_pid); });
        dispatch_resume(source);
    }

    void ended(u32 host_pid) {
        if (stopped) return;
        const auto process = processes.find(host_pid);
        if (process == processes.end()) return;
        dispatch_source_cancel(process->second);
        dispatch_release(process->second);
        processes.erase(process);
        std::vector<std::pair<u32, Window>> gone;
        for (const auto& [hwnd, window] : windows) {
            if (window.host_pid == host_pid) gone.emplace_back(hwnd, window);
        }
        for (const auto& [hwnd, window] : gone) {
            windows.erase(hwnd);
            const u32 now = tick_count32();
            if (window.visible) {
                raise({EVENT_OBJECT_HIDE, hwnd, OBJID_WINDOW, 0, window.process_id,
                       window.thread_id, now});
            }
            raise({EVENT_OBJECT_DESTROY, hwnd, OBJID_WINDOW, 0, window.process_id,
                   window.thread_id, now});
        }
    }
};

PeerWindowWatch::PeerWindowWatch(Raise raise) : m_state(std::make_unique<State>()) {
    m_state->raise = std::move(raise);
}

PeerWindowWatch::~PeerWindowWatch() {
    State* const state = m_state.get();
    dispatch_sync(state->queue, ^{
      state->stopped = true;
      for (auto& [pid, source] : state->processes) {
          if (source == nullptr) continue;
          dispatch_source_cancel(source);
          dispatch_release(source);
      }
      state->processes.clear();
    });
    // A handler the cancel came too late for still finds `stopped`.
    dispatch_sync(state->queue, ^{});
    dispatch_release(state->queue);
}

void PeerWindowWatch::add_existing() {
    State* const state = m_state.get();
    dispatch_async(state->queue, ^{
      if (state->stopped) return;
      for (const auto& entry : ipc::hwnd_registry_enumerate()) {
          if (entry.parent_hwnd != 0 && entry.parent_hwnd != windowing::HWND_DESKTOP) continue;
          if (state->windows.contains(entry.hwnd)) continue;
          state->add(entry.hwnd,
                     {entry.owner_host_pid, ipc::windows_process_id_for_host(entry.owner_host_pid),
                      entry.owner_guest_thread_id, entry.visible});
      }
    });
}

void PeerWindowWatch::note(const ipc::RemoteWinEvent& event) {
    if (event.object_id != OBJID_WINDOW || event.event < EVENT_OBJECT_CREATE ||
        event.event > EVENT_OBJECT_HIDE) {
        return;
    }
    State* const state = m_state.get();
    const ipc::RemoteWinEvent copy = event;
    dispatch_async(state->queue, ^{
      if (state->stopped) return;
      if (copy.event == EVENT_OBJECT_DESTROY) {
          state->windows.erase(copy.hwnd);
          return;
      }
      const auto known = state->windows.find(copy.hwnd);
      if (known != state->windows.end()) {
          known->second.visible = copy.event == EVENT_OBJECT_SHOW ||
                                  (known->second.visible && copy.event != EVENT_OBJECT_HIDE);
          return;
      }
      if (copy.event == EVENT_OBJECT_HIDE) return;
      const auto entry = ipc::hwnd_registry_lookup(copy.hwnd);
      if (!entry) return;
      state->add(copy.hwnd, {entry->owner_host_pid, copy.process_id, copy.thread_id,
                             copy.event == EVENT_OBJECT_SHOW});
    });
}

} // namespace vitreo::winapi::inline user32
