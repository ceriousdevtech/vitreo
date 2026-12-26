// SPDX-License-Identifier: LGPL-2.1-only

/// @file msgwaitformultipleobjects.cpp
/// @brief MsgWaitForMultipleObjects(Ex) and WaitForInputIdle.
///
/// The waits that end on either a kernel object or queue input:
/// MessageLoopManager::msg_wait_for_multiple_objects with its wake mask,
/// MWMO_ALERTABLE and MWMO_INPUTAVAILABLE rules, wait_for_input_idle with the
/// input-idle publication it waits on, and the MsgWaitForMultipleObjects /
/// MsgWaitForMultipleObjectsEx export handlers.

#include "message_loop.hpp"
#include "winapi/user32/messages/message_park_audit.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"
#include "core/base/diag_switches.hpp"
#include "ipc/input_idle.hpp"
#include "ipc/process_handle.hpp"
#include <cstdlib>
#include <chrono>
#include <cstdio>    // fprintf
#include <mutex>
#include <optional>
#include <pthread.h>
#include "core/sync/ntsync.hpp"
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

// -----------------------------------------------------------------------------
// MsgWaitForMultipleObjects
// -----------------------------------------------------------------------------

u32 MessageLoopManager::msg_wait_for_multiple_objects(const u32* handles,
                                                      u32 n_count,
                                                      bool wait_all,
                                                      u32 timeout_ms,
                                                      u32 wake_mask,
                                                      bool alertable,
                                                      bool input_available) {
    if (n_count != 0 && (!handles || !m_sync_mgr)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    // MWMO_ALERTABLE (Learn): pending QueueUserAPC ends the wait with
    // WAIT_IO_COMPLETION after the APC functions run.
    if (alertable && m_sync_mgr && m_sync_mgr->try_drain_alertable_apcs()) {
        return WAIT_IO_COMPLETION;
    }

    const u32 current_tid = ThreadManager::get_current_thread_id_static();
    note_input_idle(current_tid, IdleEvent::QueueCall);

    // Learn: MsgWaitForMultipleObjectsEx wakes on input matching dwWakeMask
    // for the calling thread's queue, on any thread that owns windows or
    // receives thread messages -- not only the primary thread. A QS_ALLINPUT
    // wait must observe posted thread messages. Object waits remain below
    // via ntsync, and AppKit pumping stays on the primary thread only.
    if (current_tid == m_queue.primary_thread_id()) {
        m_bridge.pump_events(m_queue);
    }

    const auto message_ready = [&]() -> bool {
        // wake_mask 0 still allows MsgWait to return for system/queue events
        // on Windows. Vitreo does not yet synthesize those internal events;
        // queued input must match the caller's requested QS_* classes.
        if (wake_mask == 0) {
            return false;
        }
        // Learn: without MWMO_INPUTAVAILABLE, already-seen unread input does
        // not satisfy the wait (user32_windows_probe mwmo_seen_input_*).
        const bool queued = input_available
            ? m_queue.has_input_for_thread(current_tid, m_hwnd_mgr, wake_mask)
            : m_queue.has_new_input_for_thread(current_tid, m_hwnd_mgr,
                                              wake_mask);
        if (queued) {
            return true;
        }
        // WM_PAINT and WM_TIMER are synthesized on retrieval, not stored in
        // MessageQueue. Their readiness must still satisfy QS_PAINT/QS_TIMER
        // while a caller waits; otherwise an infinite message wait sleeps
        // past a timer deadline until unrelated input arrives. Observe only:
        // waiting must neither validate the update region nor consume a timer.
        if ((wake_mask & windowing::QS::PAINT) && m_paint_mgr &&
            m_paint_mgr->find_window_needing_paint(current_tid, 0) != 0) {
            return true;
        }
        if ((wake_mask & windowing::QS::TIMER) && m_user32_ext_mgr) {
            windowing::HWND hwnd = 0;
            u64 timer_id = 0;
            GuestAddr callback = 0;
            return m_user32_ext_mgr->find_expired_timer(
                hwnd, timer_id, callback, current_tid, false);
        }
        return false;
    };

    // VITREO_MOUSE_DIAG: while a thread is parked here, record once a second
    // what it is waiting on and whether the queue says a message is ready.
    // A thread that stays parked while input is being posted to it is the
    // shape of the tooltip freeze, and VITREO_TRACE is too slow to catch it.
    static std::FILE* const wait_diag = [] () -> std::FILE* {
        const char* path = switches::diag::mouse_diag.c_str();
        if (path == nullptr || *path == '\0') return nullptr;
        return std::fopen((std::string(path) + ".wait").c_str(), "w");
    }();
    auto last_diag = std::chrono::steady_clock::now();
    const bool tracking_posts = m_user32_ext_mgr != nullptr &&
        (wake_mask & (windowing::QS::POSTMESSAGE | windowing::QS::ALLPOSTMESSAGE)) != 0;

    const auto check_ready = [&]() -> std::optional<u32> {
        if (alertable && m_sync_mgr && m_sync_mgr->try_drain_alertable_apcs()) {
            return WAIT_IO_COMPLETION;
        }
        if (tracking_posts) m_user32_ext_mgr->poll_mouse_tracking(current_tid);
        const bool msg_ready = message_ready();
        if (wait_diag != nullptr) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_diag >= std::chrono::seconds(1)) {
                last_diag = now;
                u32 head_hwnd = 0, head_msg = 0, head_tid = 0;
                int head_owner = -1;
                const usize depth = m_queue.diag_head(
                    m_hwnd_mgr, head_hwnd, head_msg, head_tid, head_owner);
                std::fprintf(wait_diag,
                             "tid=%u mask=%x n=%u msg_ready=%d has_input=%d "
                             "depth=%zu head{hwnd=%x msg=%x tgt=%u owner=%d}\n",
                             current_tid, wake_mask, n_count,
                             msg_ready ? 1 : 0,
                             m_queue.has_input_for_thread(
                                 current_tid, m_hwnd_mgr, 0xFFFFFFFFu) ? 1 : 0,
                             depth, head_hwnd, head_msg, head_tid, head_owner);
                std::fflush(wait_diag);
            }
        }

        if (n_count == 0) {
            if (msg_ready) return WAIT_OBJECT_0;
            return std::nullopt;
        }

        if (wait_all) {
            // MWMO_WAITALL: every handle signaled AND a queued message.
            // Only touch handles once a message is present so auto-reset
            // events are not consumed and then discarded.
            if (!msg_ready) return std::nullopt;
            const u32 result = m_sync_mgr->wait_for_multiple_objects(
                n_count, handles, true, 0);
            if (result == WAIT_FAILED) return result;
            // Learn: WAIT_ABANDONED_0..+n-1 still means every object was
            // acquired (ownership granted); must not discard and re-wait.
            if (result == WAIT_OBJECT_0 ||
                (result >= WAIT_ABANDONED &&
                 result < WAIT_ABANDONED + n_count)) {
                return result;
            }
            return std::nullopt;
        }

        const u32 result = m_sync_mgr->wait_for_multiple_objects(
            n_count, handles, false, 0);
        if (result != WAIT_TIMEOUT) return result;
        if (msg_ready) return WAIT_OBJECT_0 + n_count;
        return std::nullopt;
    };

    if (auto result = check_ready()) return *result;
    if (timeout_ms == 0) return WAIT_TIMEOUT;
    note_input_idle(current_tid, IdleEvent::BlockingWait);

    const bool infinite = (timeout_ms == 0xFFFFFFFFu);
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(infinite ? 100000 : timeout_ms);
    constexpr auto kPumpInterval = std::chrono::milliseconds(16);
    auto last_pump = std::chrono::steady_clock::now();

    // Every wake source this wait has is event-driven: a handle signal wakes
    // the ntsync park (and, on the AppKit thread, the run loop); a queue post
    // wakes the run loop and the per-thread message event registered below;
    // native input wakes nextEvent. The only thing that has to be timed is the
    // next due WM_TIMER, so the park lasts until then (capped to bound a wake
    // the loop could still miss, e.g. a paint invalidated from another
    // thread), not a fixed 16 ms slice.
    constexpr u32 kParkCapMs = 100;
    const auto park_budget_ms = [&](u32 remaining_ms) -> u32 {
        u32 ms = remaining_ms < kParkCapMs ? remaining_ms : kParkCapMs;
        if ((wake_mask & windowing::QS::TIMER) && m_user32_ext_mgr) {
            const u32 due = m_user32_ext_mgr->next_timer_due_ms(current_tid);
            if (due < ms) ms = due;
        }
        if (tracking_posts) ms = std::min(ms, m_user32_ext_mgr->mouse_tracking_wait_ms(current_tid));
        return ms;
    };
    MessageParkAudit park_audit(
        "MsgWaitForMultipleObjects", kParkCapMs,
        {m_queue, m_hwnd_mgr, m_paint_mgr, m_user32_ext_mgr}, current_tid,
        missed_wake_sources_for_mask(wake_mask));

    // Alertable waits park on the thread's APC ntsync event (same object
    // note_apc_queued signals). Message posts poke that same event so one
    // extra wait slot covers both APC and queue wakes.
    const u64 apc_ev = (alertable && m_sync_mgr)
                           ? m_sync_mgr->apc_wait_object_for_current_thread()
                           : 0;

    // A worker MsgWait parks on its handles in ntsync, which a PostMessage
    // cannot see, and so does a main-thread one whose run-loop park is
    // refused. Give the thread an auto-reset message event, waited on beside
    // the handles, that every queue post signals. A stale signal from an
    // earlier wait only costs one extra readiness check.
    const bool handle_wait = (n_count > 0 && !wait_all);
    static thread_local ntsync::ObjectId t_msg_event = 0;
    struct WakeRegistration {
        windowing::MessageQueue* queue = nullptr;
        u64 token = 0;
        ~WakeRegistration() { if (queue) queue->unregister_thread_wake(token); }
    } wake_registration;
    if (handle_wait || apc_ev != 0) {
        ntsync::ObjectId ev = apc_ev;
        if (ev == 0) {
            if (t_msg_event == 0) {
                t_msg_event = ntsync::global().create_event(
                    /*manual_reset=*/false, /*initial_state=*/false);
            }
            ev = t_msg_event;
        }
        wake_registration.token = m_queue.register_thread_wake(current_tid, [ev]() {
            (void)ntsync::global().set_event(ev);
        });
        wake_registration.queue = &m_queue;
        // A post that landed between the readiness check above and the
        // registration would otherwise be missed until the next wake.
        if (auto result = check_ready()) return *result;
    }

    const bool on_main = pthread_main_np() != 0;
    struct ParkArm {
        SyncManager* sync; u64 token = 0;
        ~ParkArm() { if (sync) sync->disarm_gui_wake(token); }
    } park_arm{on_main ? m_sync_mgr : nullptr};
    // A worker with no handle park waits on the thread's wake generation, read
    // before each readiness check: every post, send, InvalidateRect and
    // cross-thread SetTimer bumps it, and check_ready applies dwWakeMask.
    const bool generation_park = !on_main && !(n_count > 0 && !wait_all) &&
                                 !(apc_ev != 0 && m_sync_mgr);

    for (;;) {
        if (m_queue.shutdown_requested()) return WAIT_FAILED;
        // Arm the wake for exactly these handles before this iteration's
        // readiness check, so a signal or post landing after the check is
        // delivered as an event and nothing else wakes the park.
        const windowing::MessageQueue::HostParkScope host_park(
            m_queue, current_tid, on_main);
        if (park_arm.sync) {
            park_arm.sync->arm_gui_wake(park_arm.token, n_count, handles);
        }
        const u64 generation = (generation_park || on_main)
            ? m_queue.wake_generation(current_tid) : 0;
        if (auto result = check_ready()) return *result;

        auto now = std::chrono::steady_clock::now();
        if (!infinite && now >= deadline) return WAIT_TIMEOUT;

        u32 remaining_ms = 0xFFFFFFFFu;
        if (!infinite) {
            const auto rem =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now)
                    .count();
            if (rem <= 0) return WAIT_TIMEOUT;
            remaining_ms = static_cast<u32>(rem);
        }
        const u32 slice_ms = park_budget_ms(remaining_ms);
        park_audit.before_park(slice_ms);

        const u64 extra = apc_ev != 0 ? apc_ev : (handle_wait ? t_msg_event : 0);
        if (auto result = park_msg_wait(
                {handles, n_count, wait_all, current_tid, extra, generation},
                slice_ms)) {
            return *result;
        }

        const auto ready = check_ready();
        park_audit.after_park(ready && (*ready < WAIT_OBJECT_0 + n_count ||
                                        (*ready >= WAIT_ABANDONED &&
                                         *ready < WAIT_ABANDONED + n_count)));
        if (ready) return *ready;

        now = std::chrono::steady_clock::now();
        if (!infinite && now >= deadline) return WAIT_TIMEOUT;

        if (current_tid == m_queue.primary_thread_id() && now - last_pump >= kPumpInterval) {
            m_bridge.pump_events(m_queue);
            last_pump = now;
            if (auto result = check_ready()) return *result;
        }
    }
}

std::optional<u32> MessageLoopManager::park_msg_wait(const MsgWaitPark& park,
                                                     u32 slice_ms) {
    const bool handle_wait = park.n_count > 0 && !park.wait_all;
    const bool on_main = pthread_main_np() != 0;
    // wait_all: a handle becoming signaled does not wake the queue or
    // run-loop park; keep the short re-check for that rarely used form.
    constexpr u32 kWaitAllSliceMs = 16;
    if (park.wait_all && (on_main || park.extra == 0) &&
        slice_ms > kWaitAllSliceMs) {
        slice_ms = kWaitAllSliceMs;
    }
    if (on_main) {
        // The host main thread cannot sit in pthread_cond_wait: AppKit only
        // delivers mouse/keyboard while CFRunLoop is running. wait_events
        // parks in nextEvent; ntsync set_host_wake and the queue's host wake
        // poke that runloop.
        const u32 tid = park.tid;
        const u64 generation = park.generation;
        if (m_bridge.wait_events(m_queue, slice_ms, [this, tid, generation] {
                return m_queue.wake_generation(tid) != generation;
            })) {
            m_bridge.pump_events(m_queue);
            return std::nullopt;
        }
        // Refused inside a nested native dispatch: wait on this wait's own
        // sources as a worker does, a pump slice at a time, so each turn's
        // wait_events still runs main-thread work other threads queued.
        constexpr u32 kRefusedSliceMs = 16;
        if (slice_ms > kRefusedSliceMs) slice_ms = kRefusedSliceMs;
    }
    if (handle_wait) {
        const u32 result = m_sync_mgr->wait_for_multiple_objects(
            park.n_count, park.handles, false, slice_ms, park.extra);
        // The extra slot (APC and/or message poke) is left to the readiness
        // check, which tells WAIT_IO_COMPLETION from QS_* input.
        if (result != WAIT_OBJECT_0 + park.n_count && result != WAIT_TIMEOUT) {
            return result;
        }
    } else if (park.extra != 0) {
        // nCount==0 / wait_all + alertable: park on the APC event so a
        // QueueUserAPC ends the wait without a busy poll. Message posts poke
        // the same event via register_thread_wake.
        const ntsync::ObjectId id = park.extra;
        (void)ntsync::global().wait(
            &id, 1, /*wait_all=*/false, slice_ms, park.tid, nullptr);
    } else {
        // nCount==0 or wait_all: wait for a posted message (and for wait_all,
        // then 0-timeout handle check via the readiness check).
        (void)m_queue.wait_for_thread_wake(
            park.tid, park.generation, std::chrono::milliseconds(slice_ms));
    }
    return std::nullopt;
}

u32 MessageLoopManager::wait_for_input_idle(u64 process_handle, u32 timeout_ms) {
    // user32_windows_probe wfii_current_process: GetCurrentProcess() →
    // WAIT_FAILED and leaves last-error untouched.
    if (process_handle == 0xFFFFFFFFFFFFFFFFull ||
        process_handle == 0xFFFFFFFFull) {
        return WAIT_FAILED;
    }
    if (!m_sync_mgr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    const Handle h = static_cast<Handle>(process_handle);
    u32 pid = 0;
    if (!m_sync_mgr->process_pid(h, pid)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    ipc::ProcessObject* po = ipc::find_tracked_process(static_cast<pid_t>(pid));
    if (po == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    // wait_input_idle_probe console rows: 0x5bf.
    constexpr u32 ERROR_NOT_GUI_PROCESS = 1471;
    switch (ipc::wait_for_input_idle(*po, timeout_ms)) {
        case ipc::InputIdleWait::Idle:
        case ipc::InputIdleWait::ExitedWhileWaiting:
            return 0;
        case ipc::InputIdleWait::Timeout:
            return WAIT_TIMEOUT;
        case ipc::InputIdleWait::NotGuiProcess:
            set_last_error(ERROR_NOT_GUI_PROCESS);
            return WAIT_FAILED;
        case ipc::InputIdleWait::AlreadyExited:
            return WAIT_FAILED;
        case ipc::InputIdleWait::Unavailable:
            break;
    }
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    return WAIT_FAILED;
}

namespace {
constexpr u32 kIdlePeekCall = 100;
constexpr auto kIdleQuietTime = std::chrono::milliseconds(1000);
} // namespace

struct MessageLoopManager::InputIdleThreads {
    struct Thread {
        bool seen = false;
        /// No reference: the thread's first USER32 call was a peek.
        std::optional<std::chrono::steady_clock::time_point> reference;
        /// PeekMessage calls, empty or not, up to kIdlePeekCall.
        u32 peeks = 0;
        /// A peek after the kIdlePeekCall-th has started.
        bool past_peek_call = false;
    };
    std::mutex mutex;
    std::unordered_map<u32, Thread> threads;
    /// The primary thread's USER32 start.
    std::chrono::steady_clock::time_point created = std::chrono::steady_clock::now();
};

std::shared_ptr<MessageLoopManager::InputIdleThreads>
MessageLoopManager::make_input_idle_threads() {
    return std::make_shared<InputIdleThreads>();
}

void MessageLoopManager::note_input_idle(u32 tid, IdleEvent event) {
    ipc::InputIdleBlock* block =
        m_input_idle ? m_input_idle : ipc::current_process_input_idle();
    if (block == nullptr ||
        (block->state() & ipc::InputIdleBlock::kInputIdle) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    bool idle = event == IdleEvent::BlockingWait;
    {
        std::lock_guard lock(m_idle_threads->mutex);
        auto& thread = m_idle_threads->threads[tid];
        if (!thread.seen) {
            thread.seen = true;
            if (tid == m_queue.primary_thread_id()) {
                thread.reference = m_idle_threads->created;
            } else if (event != IdleEvent::PeekCall) {
                thread.reference = now;
            }
        }
        if (event == IdleEvent::PeekCall) {
            if (thread.peeks == kIdlePeekCall) {
                thread.past_peek_call = true;
            } else {
                ++thread.peeks;
            }
        }
        if (event == IdleEvent::MessageRemoved) thread.reference = now;
        if (event == IdleEvent::EmptyPeek) {
            idle = (thread.peeks == kIdlePeekCall && !thread.past_peek_call) ||
                   !thread.reference || now - *thread.reference >= kIdleQuietTime;
        }
    }
    // Learn WaitForInputIdle: idle is "waiting for user input with no input
    // pending", so a wait that a filter or wake mask lets block while input
    // is queued for the thread does not count.
    if (!idle ||
        m_queue.has_input_for_thread(tid, m_hwnd_mgr, windowing::QS::ALLINPUT)) {
        return;
    }
    block->publish(ipc::InputIdleBlock::kInputIdle);
}

static bool read_wait_handles(Marshaler& m, u32 count, GuestAddr handles_ptr,
                              std::vector<u32>& handles) {
    constexpr u32 MAXIMUM_WAIT_OBJECTS = 64;
    if (count >= MAXIMUM_WAIT_OBJECTS || (count != 0 && handles_ptr == 0)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return false;
    }

    handles.reserve(count);
    const usize stride = m.cpu_is_64bit() ? sizeof(u64) : sizeof(u32);
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr address = handles_ptr + static_cast<GuestAddr>(i) * stride;
        if (m.cpu_is_64bit()) {
            auto value = m.read_u64(address);
            if (value.is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                return false;
            }
            handles.push_back(static_cast<u32>(value.value()));
        } else {
            auto value = m.read_u32(address);
            if (value.is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                return false;
            }
            handles.push_back(value.value());
        }
    }
    return true;
}

void impl_MsgWaitForMultipleObjects(Marshaler& m, MessageLoopManager& mlm) {
    auto n_count    = static_cast<u32>(m.arg(0));
    const GuestAddr handles_ptr = m.arg_ptr(1);
    const bool wait_all = m.arg(2) != 0;
    auto timeout_ms = static_cast<u32>(m.arg(3));
    auto wake_mask  = static_cast<u32>(m.arg(4));

    std::vector<u32> handles;
    if (!read_wait_handles(m, n_count, handles_ptr, handles)) {
        m.set_return(0xFFFFFFFFu);
        return;
    }

    VITREO_TRACE( "[msgloop] MsgWaitForMultipleObjects: nCount=%u timeout=%u wakeMask=0x%x\n",
                 n_count, timeout_ms, wake_mask);

    u32 result = mlm.msg_wait_for_multiple_objects(
        handles.data(), n_count, wait_all, timeout_ms, wake_mask);

    VITREO_TRACE( "[msgloop] MsgWaitForMultipleObjects -> 0x%x\n", result);
    m.set_return(result);
}

void impl_MsgWaitForMultipleObjectsEx(Marshaler& m, MessageLoopManager& mlm) {
    const u32 n_count = static_cast<u32>(m.arg(0));
    const GuestAddr handles_ptr = m.arg_ptr(1);
    const u32 timeout_ms = static_cast<u32>(m.arg(2));
    const u32 wake_mask = static_cast<u32>(m.arg(3));
    // DWORD dwFlags sits in the x64 stack slot: low dword only.
    const u32 flags = m.arg32(4);
    constexpr u32 MWMO_WAITALL = 0x0001;
    constexpr u32 MWMO_ALERTABLE = 0x0002;
    constexpr u32 MWMO_INPUTAVAILABLE = 0x0004;
    constexpr u32 VALID_FLAGS = 0x0007;

    if ((flags & ~VALID_FLAGS) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0xFFFFFFFFu);
        return;
    }

    std::vector<u32> handles;
    if (!read_wait_handles(m, n_count, handles_ptr, handles)) {
        m.set_return(0xFFFFFFFFu);
        return;
    }

    const u32 result = mlm.msg_wait_for_multiple_objects(
        handles.data(), n_count, (flags & MWMO_WAITALL) != 0,
        timeout_ms, wake_mask, (flags & MWMO_ALERTABLE) != 0,
        (flags & MWMO_INPUTAVAILABLE) != 0);
    if (windowing::diag::msg_pump_diag()) {
        std::fprintf(stderr,
                     "[msgpump-diag] MsgWaitEx tid=%u n=%u timeout=%u "
                     "wake=0x%x flags=0x%x -> 0x%x\n",
                     ThreadManager::get_current_thread_id_static(),
                     n_count, timeout_ms, wake_mask, flags, result);
        std::fflush(stderr);
    }
    m.set_return(result);
}

} // namespace vitreo::winapi::user32
