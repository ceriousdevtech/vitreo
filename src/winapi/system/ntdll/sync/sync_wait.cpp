#include "winapi/common/object_access_constants.hpp"
// SPDX-License-Identifier: LGPL-2.1-only

/// @file sync_wait.cpp
/// @brief Wait functions on SyncManager.
///
/// WaitForSingleObject, WaitForMultipleObjects and SignalObjectAndWait,
/// delegating to ntsync::Manager for atomic resolution, with the APC / alert
/// wait objects and the GUI wake that end a wait early.

#include <string>
#include <cctype>
#include "sync.hpp"
#include "missed_wake_audit.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/ntdll_switches.hpp"
#include "graphics/common/perf_diag.hpp"
#include "winapi/common/timer_resolution.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/sync/ntsync.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "ipc/named_sync.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <vector>

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// Wait Functions  (delegates to ntsync::Manager for atomic resolution)
// =============================================================================

u32 SyncManager::wait_for_single_object(
    Handle h, u32 milliseconds, SyncTraceContext trace, u64* blocked_ns) {
    constexpr u32 kLongCausalWaitMs = 15;
    constexpr u64 kLongCausalWaitNs = kLongCausalWaitMs * 1'000'000ull;
    if (m_causal_trace_handle == NULL_HANDLE || h != m_causal_trace_handle ||
        milliseconds < kLongCausalWaitMs) {
        return wait_for_single_object_impl(
            h, milliseconds, trace, &m_shutdown, blocked_ns);
    }
    std::weak_ptr<SyncEvent> wait_event;
    {
        std::shared_lock lock(m_mutex);
        const auto found = m_events.find(h);
        if (found != m_events.end() && !found->second->waitable_timer) {
            wait_event = found->second;
        }
    }
    u64 local_blocked_ns = 0;
    const u32 result = wait_for_single_object_impl(
        h, milliseconds, trace, &m_shutdown, &local_blocked_ns);
    if (blocked_ns) *blocked_ns += local_blocked_ns;
    if (result == WAIT_OBJECT_0 && local_blocked_ns >= kLongCausalWaitNs) {
        trace_event_wait_completed(h, milliseconds, trace, local_blocked_ns,
                                   wait_event);
    }
    return result;
}

u32 SyncManager::signal_object_and_wait(
    Handle signal, Handle wait, u32 milliseconds, bool alertable) {
    if (signal == NULL_HANDLE || wait == NULL_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }

    // The signal is unconditional: an APC that ends the wait does not undo it
    // (Learn; handles_waits_probe soaw_apc_pending signals, then 0xC0).
    const HandleType signal_type = m_handles.get_type(signal);
    bool signaled = false;
    switch (signal_type) {
    case HandleType::Event:
        signaled = set_event(signal);
        break;
    case HandleType::Mutex:
        signaled = release_mutex(signal);
        break;
    case HandleType::Semaphore:
        signaled = release_semaphore(signal, 1, nullptr);
        break;
    default:
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    if (!signaled) {
        // release_mutex / release_semaphore / set_event set GetLastError
        // (ERROR_NOT_OWNER / ERROR_TOO_MANY_POSTS / ERROR_INVALID_HANDLE).
        // Do not overwrite with a blanket INVALID_HANDLE.
        if (get_last_error() == 0) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
        }
        return WAIT_FAILED;
    }

    if (!alertable) {
        return wait_for_single_object(wait, milliseconds);
    }

    // Park on the object and this thread's APC event together: an APC
    // queued while parked ends the wait immediately, per the alertable
    // contract, with no re-check slice.
    const bool infinite = milliseconds == INFINITE_WAIT;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(infinite ? 0 : milliseconds);
    const u64 apc_ev = apc_wait_object_for_current_thread();
    for (bool first_probe = true;; first_probe = false) {
        if (try_drain_alertable_apcs()) {
            return WAIT_IO_COMPLETION;
        }
        u32 remaining = INFINITE_WAIT;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                // A zero/elapsed timeout still tests the object once.
                if (!first_probe) return WAIT_TIMEOUT;
                remaining = 0;
            } else {
                remaining = static_cast<u32>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(deadline - now).count());
            }
        }
        const u32 result = wait_for_multiple_objects(
            1, &wait, /*wait_all=*/false, remaining, apc_ev);
        if (result == WAIT_OBJECT_0 + 1) continue;   // APC event: drain above
        return result;
    }
}

void SyncManager::arm_host_park(u64& token, const u64* nt_ids, u32 count) {
    if (token == 0) {
        token = ntsync::global().arm_host_wake(
            ThreadManager::get_current_thread_id_static(), nt_ids, count);
        m_host_park_depth.fetch_add(1, std::memory_order_acq_rel);
    }
    if (m_wait_park_arm) m_wait_park_arm(true);
}

void SyncManager::disarm_host_park(u64& token) {
    if (token == 0) return;
    // Closed while still counted as parked, so the wake an enclosing arm
    // gets from ntsync is not dropped by the run loop.
    ntsync::global().disarm_host_wake(token);
    token = 0;
    if (m_host_park_depth.fetch_sub(1, std::memory_order_acq_rel) == 1 &&
        m_wait_park_arm) {
        m_wait_park_arm(false);
    }
}

void SyncManager::arm_gui_wake(u64& token, u32 count, const Handle* handles) {
    if (token != 0) {
        arm_host_park(token, nullptr, 0);
        return;
    }
    std::vector<ntsync::ObjectId> ids;
    ids.reserve(count);
    {
        std::shared_lock<HostRwLock> lock(m_mutex);
        for (u32 i = 0; i < count; ++i) {
            const Handle h = handles[i];
            if (resolve_shared(h)) continue;
            u64 id = 0;
            if (m_handles.get_type(h) == HandleType::Thread) {
                auto* gt = m_handles.get_as<GuestThread>(h, HandleType::Thread);
                if (gt) id = gt->nt_id;
            } else if (m_handles.get_type(h) == HandleType::Process) {
                auto* po = static_cast<ipc::ProcessObject*>(
                    m_handles.get(h, HandleType::Process));
                if (po) id = po->exit_event;
            } else {
                id = resolve_nt_id(h);
            }
            if (id != 0) ids.push_back(id);
        }
    }
    arm_host_park(token, ids.data(), static_cast<u32>(ids.size()));
}

void SyncManager::disarm_gui_wake(u64& token) {
    disarm_host_park(token);
}

u64 SyncManager::apc_wait_object_for_current_thread() {
    const u32 tid = ThreadManager::get_current_thread_id_static();
    std::lock_guard<std::mutex> lk(m_apc_events_mutex);
    auto it = m_apc_events.find(tid);
    if (it != m_apc_events.end()) return it->second;
    const u64 id = ntsync::global().create_event(/*manual_reset=*/false,
                                                 /*initial_state=*/false);
    m_apc_events.emplace(tid, id);
    return id;
}

u64 SyncManager::alert_wait_object_for_thread(u32 thread_id) {
    std::lock_guard<std::mutex> lk(m_apc_events_mutex);
    auto it = m_alert_events.find(thread_id);
    if (it != m_alert_events.end()) return it->second;
    const u64 id = ntsync::global().create_event(/*manual_reset=*/false,
                                                 /*initial_state=*/false);
    m_alert_events.emplace(thread_id, id);
    return id;
}

void SyncManager::discard_alert_wait_object(u32 thread_id) {
    u64 id = 0;
    {
        std::lock_guard<std::mutex> lk(m_apc_events_mutex);
        auto it = m_alert_events.find(thread_id);
        if (it == m_alert_events.end()) return;
        id = it->second;
        m_alert_events.erase(it);
    }
    ntsync::global().destroy(id);
}

void SyncManager::signal_apc_wait_object(u32 thread_id) {
    u64 id = 0;
    {
        std::lock_guard<std::mutex> lk(m_apc_events_mutex);
        auto it = m_apc_events.find(thread_id);
        if (it == m_apc_events.end()) return;
        id = it->second;
    }
    (void)ntsync::global().set_event(id);
}

u32 SyncManager::wait_for_single_object_cancellable(
    Handle h, u32 milliseconds,
    const std::atomic<bool>& cancel_requested,
    SyncTraceContext trace) {
    return wait_for_single_object_impl(
        h, milliseconds, trace, &cancel_requested, nullptr);
}

void SyncManager::log_wait_kind(Handle h, u32 milliseconds) {
    const bool s_log_kinds = switches::ntdll::log_wait_kinds.enabled();
    if (!s_log_kinds) return;
    static std::mutex kind_mu;
    static std::set<Handle> kind_seen;
    {
        std::lock_guard<std::mutex> lk(kind_mu);
        if (!kind_seen.insert(h).second) return;
    }
    std::string kname;
    const char* kkind = "unknown";
    {
        std::shared_lock<HostRwLock> lock(m_mutex);
        if (auto it = m_events.find(h); it != m_events.end()) {
            kname = it->second->name;
            kkind = "event";
        } else if (auto mi = m_mutexes.find(h); mi != m_mutexes.end()) {
            kname = mi->second->name; kkind = "mutex";
        } else if (auto si = m_semaphores.find(h); si != m_semaphores.end()) {
            kname = si->second->name; kkind = "semaphore";
        } else if (m_handles.get_type(h) == HandleType::Thread) {
            kkind = "thread";
        } else if (m_handles.get_type(h) == HandleType::Process) {
            kkind = "process";
        }
    }
    std::fprintf(stderr,
                 "[wait-kind] h=0x%04x kind=%s type=%u name='%s' timeout=%s\n",
                 static_cast<unsigned>(h), kkind,
                 static_cast<unsigned>(m_handles.get_type(h)), kname.c_str(),
                 milliseconds == INFINITE_WAIT ? "INFINITE" : "timed");
}

// A thread can never wait on itself: GetCurrentThread() / GetCurrentProcess()
// pseudohandles.
u32 SyncManager::wait_on_pseudo_handle(
    u32 milliseconds, const std::atomic<bool>* cancel_requested) {
    if (milliseconds == 0) return WAIT_TIMEOUT;
    if (milliseconds != INFINITE_WAIT) {
        std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
        return WAIT_TIMEOUT;
    }
    // Learn: INFINITE waits until the object is signaled. Current-process /
    // current-thread pseudo handles are not signaled while this guest is
    // alive, so park until shutdown instead of inventing WAIT_TIMEOUT.
    while (!m_shutdown.load(std::memory_order_acquire) &&
           (cancel_requested == nullptr ||
            !cancel_requested->load(std::memory_order_acquire))) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return WAIT_FAILED;
}

// VITREO_LOG_WAITS=1: the first INFINITE wait per (thread, handle).
void SyncManager::log_infinite_wait_entry(Handle h) {
    static std::mutex s_seen_mu;
    static std::set<std::pair<u32, Handle>> s_seen;
    const u32 wait_tid = ThreadManager::get_current_thread_id_static();
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(s_seen_mu);
        first = s_seen.emplace(wait_tid, h).second;
    }
    if (first) {
        std::string wname;
        const char* wkind = "local";
        {
            std::shared_lock<HostRwLock> lock(m_mutex);
            if (auto it = m_events.find(h); it != m_events.end()) {
                wname = it->second->name; wkind = "event";
            } else if (auto mi = m_mutexes.find(h); mi != m_mutexes.end()) {
                wname = mi->second->name; wkind = "mutex";
            } else if (auto si = m_semaphores.find(h);
                       si != m_semaphores.end()) {
                wname = si->second->name; wkind = "semaphore";
            } else if (m_handles.get_type(h) == HandleType::Thread) {
                wkind = "thread";
                if (auto* gt = m_handles.get_as<GuestThread>(
                        h, HandleType::Thread)) {
                    ipc::ipc_log(
                        "WaitEnter INFINITE h=0x%x kind=thread target_tid=%u waiter_tid=%u",
                        static_cast<unsigned>(h), gt->thread_id,
                        wait_tid);
                    first = false; // already logged
                }
            } else if (m_handles.get_type(h) == HandleType::Process) {
                wkind = "process";
            }
        }
        if (first) {
        ipc::ipc_log("WaitEnter INFINITE h=0x%x kind=%s name='%s' tid=%u",
                     static_cast<unsigned>(h), wkind, wname.c_str(),
                     wait_tid);
        }
    }
}

// Finds a local event/mutex/semaphore's SharedSyncObject (and its ntsync id).
void SyncManager::lookup_shared_wait_target(
    Handle h, std::shared_ptr<ipc::SharedSyncObject>& shared,
    std::string& name, const char*& kind, u64& resolved_local_nt_id) {
    std::shared_lock<HostRwLock> lock(m_mutex);
    if (auto it = m_events.find(h); it != m_events.end()) {
        shared = it->second->shared;
        resolved_local_nt_id = it->second->nt_id;
        if (shared) {
            name = it->second->name;
            kind = "event";
        }
    } else if (auto mi = m_mutexes.find(h); mi != m_mutexes.end()) {
        shared = mi->second->shared;
        resolved_local_nt_id = mi->second->nt_id;
        if (shared) {
            name = mi->second->name;
            kind = "mutex";
        }
    } else if (auto si = m_semaphores.find(h); si != m_semaphores.end()) {
        shared = si->second->shared;
        resolved_local_nt_id = si->second->nt_id;
        if (shared) {
            name = si->second->name;
            kind = "semaphore";
        }
    }
}

// Waits on a cross-process named sync object through shared memory, so a
// peer in another host process can release us.
u32 SyncManager::wait_shared_sync_object(
    ipc::SharedSyncObject* object, const std::string& name, const char* kind,
    u32 milliseconds, const std::atomic<bool>* cancel_requested,
    u64* blocked_ns) {
    ipc::SharedSyncObject* arr[1] = {object};
    u32 tid = ThreadManager::get_current_thread_id_static();
    // On the GUI thread, slice the wait and pump AppKit between
    // slices so worker-thread CreateWindowEx / CFRunLoopPerformBlock
    // work can complete (otherwise UIManagerStarted deadlocks).
    constexpr u32 kPumpSliceMs = 16;
    const bool pump =
        (tid == (m_thread_manager ? m_thread_manager->main_thread_id() : 1u) && m_wait_pump && milliseconds != 0 &&
         (!m_wait_pump_needed || m_wait_pump_needed()));
    // Peer signals cannot wake this process's run loop yet, so the
    // shared-object path still polls; the park only drains AppKit.
    auto gui_pump = [&]() {
        if (m_wait_park) m_wait_park(0); else m_wait_pump();
    };
    u32 r = WAIT_TIMEOUT;
    if (!pump) {
        r = ipc::wait_set(
            arr, 1, /*wait_all=*/false, milliseconds, tid,
            cancel_requested, blocked_ns, &m_shutdown);
    } else if (milliseconds == INFINITE_WAIT) {
        for (;;) {
            if (m_shutdown.load(std::memory_order_acquire) ||
                (cancel_requested != nullptr &&
                 cancel_requested->load(std::memory_order_acquire))) {
                return WAIT_FAILED;
            }
            r = ipc::wait_set(
                arr, 1, /*wait_all=*/false, kPumpSliceMs, tid,
                cancel_requested, blocked_ns);
            if (r != WAIT_TIMEOUT) break;
            gui_pump();
        }
    } else {
        u32 remaining = milliseconds;
        for (;;) {
            if (m_shutdown.load(std::memory_order_acquire) ||
                (cancel_requested != nullptr &&
                 cancel_requested->load(std::memory_order_acquire))) {
                return WAIT_FAILED;
            }
            const u32 slice =
                remaining < kPumpSliceMs ? remaining : kPumpSliceMs;
            r = ipc::wait_set(
                arr, 1, /*wait_all=*/false, slice, tid,
                cancel_requested, blocked_ns);
            if (r != WAIT_TIMEOUT) break;
            remaining -= slice;
            if (remaining == 0) break;
            gui_pump();
        }
    }
    ipc::ipc_log("Wait(shared %s) '%s' timeout=%u -> %s",
                 kind, name.c_str(), milliseconds,
                 r == 0 ? "SIGNALED" : (r == WAIT_TIMEOUT ? "timeout" : "other"));
    return r;
}

// -------------------------------------------------------------------------
// Resolve handle to an ntsync ObjectId.  Thread handles carry their own
// manual-reset completion event in `GuestThread::nt_id`; all other
// synchronization handles resolve via SyncManager's maps. Returns false
// (last error set) when the handle has no waitable object.
// -------------------------------------------------------------------------
bool SyncManager::resolve_wait_nt_id(Handle h, HandleType type, u32 milliseconds,
                                     u64& nt_id) {
    if (type == HandleType::Thread) {
        auto* gt = m_handles.get_as<GuestThread>(h, HandleType::Thread);
        if (!gt) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return false;
        }
        nt_id = gt->nt_id;
        if (milliseconds == INFINITE_WAIT &&
            environment_flag_enabled("VITREO_THREAD_DIAG")) {
            log_thread_wait_target(h, gt);
        }
    } else if (type == HandleType::Process) {
        // A process handle's exit event fires when the tracked host process
        // exits. Process identity/liveness is a base CreateProcess contract,
        // independent of the optional shared-object IPC feature gate.
        auto* po = static_cast<ipc::ProcessObject*>(
            m_handles.get(h, HandleType::Process));
        if (po) nt_id = po->exit_event;
    }
    if (nt_id == 0) {
        // Local events/mutexes/semaphores and extra waitables (ConsoleInput,
        // memory-resource notification). Must run even when IPC is enabled:
        // those handles are not SharedSyncObject entries.
        std::shared_lock<HostRwLock> lock(m_mutex);
        nt_id = resolve_nt_id(h);
    }
    if (nt_id == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return false;
    }
    return true;
}

// VITREO_THREAD_DIAG: the first INFINITE wait per (waiter, thread handle).
void SyncManager::log_thread_wait_target(Handle h, const GuestThread* gt) {
    static std::mutex s_thread_wait_diag_mu;
    static std::vector<std::pair<u32, Handle>> s_thread_wait_diag_seen;
    const u32 self = ThreadManager::get_current_thread_id_static();
    const std::pair<u32, Handle> key{self, h};
    std::lock_guard lock(s_thread_wait_diag_mu);
    if (s_thread_wait_diag_seen.size() < 128 &&
        std::find(s_thread_wait_diag_seen.begin(),
                  s_thread_wait_diag_seen.end(),
                  key) == s_thread_wait_diag_seen.end()) {
        s_thread_wait_diag_seen.push_back(key);
        std::fprintf(
            stderr,
            "[thread-diag] pid=%d wait-target self=%u handle=0x%x "
            "target=%u start=0x%llx nt=0x%llx\n",
            static_cast<int>(::getpid()), self, h, gt->thread_id,
            static_cast<unsigned long long>(gt->start_address),
            static_cast<unsigned long long>(gt->nt_id));
    }
}

// Waits on a local ntsync object, pumping/parking AppKit on the GUI thread.
// Stores the wait's start time in `wait_start` (left alone for a wait that is
// infinite or does not block) and its ntsync result in `r`.
// Returns false when the wait must end with WAIT_FAILED at once (shutdown or
// cancellation while sliced).
bool SyncManager::wait_local_sync_object(
    u64 nt_id, u32 milliseconds, const std::atomic<bool>* cancel_requested,
    u64* blocked_ns, std::chrono::steady_clock::time_point& wait_start,
    u32& r) {
    ntsync::ObjectId id = nt_id;
    u32 tid = ThreadManager::get_current_thread_id_static();
    // Same GUI-thread AppKit pump as the shared-object path above. Local
    // events (CreateEvent followed by WaitForSingleObject) otherwise
    // deadlock when a worker's CreateDialogIndirectParam →
    // vtr_run_on_main_sync needs the GUI thread's CFRunLoop. MS Learn warns
    // WFSO on a window-creating thread can deadlock; Vitreo serializes Cocoa
    // UI onto guest tid 1, so slicing + pump is required host plumbing.
    constexpr u32 kPumpSliceMs = 16;
    // With a run-loop park installed the GUI thread no longer sleeps a fixed
    // slice: it probes the object, then parks in AppKit until an ntsync
    // signal, a queue post, or a worker's main-thread block wakes the run
    // loop. kParkCapMs only bounds a wake the run loop could miss.
    constexpr u32 kParkCapMs = 100;
    const bool pump = (tid == (m_thread_manager ? m_thread_manager->main_thread_id() : 1u) && m_wait_pump && milliseconds != 0 &&
                 (!m_wait_pump_needed || m_wait_pump_needed()));
    const bool use_park = static_cast<bool>(m_wait_park);
    const u32 probe_ms = use_park ? 0u : kPumpSliceMs;
    CappedParkTimer park_audit(kParkCapMs);
    auto gui_park = [&](u32 cap_ms) {
        const diagnostics::wait_trace::Span span(diagnostics::wait_trace::Kind::NtObject, id);
        (void)park_audit.begin(use_park ? cap_ms : 0u);
        if (use_park) m_wait_park(cap_ms); else m_wait_pump();
        (void)park_audit.end();
    };
    struct HostParkArm {
        SyncManager& sync;
        u64 token = 0;
        ~HostParkArm() { sync.disarm_host_park(token); }
    } host_arm{*this};
    // Arm this object's wake before every probe so a signal between probe
    // and park is delivered, and only that object's signal wakes the park.
    auto gui_arm = [&]() {
        if (!pump || !use_park) return;
        const ntsync::ObjectId armed = id;
        arm_host_park(host_arm.token, &armed, 1);
    };
    // WaitForSingleObject never pumps on Windows; the park only keeps AppKit
    // events moving while the GUI thread is blocked for long. A park costs a
    // hop through the host main thread at both ends, and CoreAnimation/GCD
    // traffic ends it spuriously, so a wait satisfied within one pump slice
    // (the latency native events had under the slicing design, and the
    // cadence of the host main thread's own run-loop service in run.cpp)
    // waits on the object directly and parks only after that. Main work
    // queued by workers never needs this thread: the host main thread drains
    // it itself, and WaitForMultipleObjects already waits without parking.
    // Only a wait that can time out ever looks at it.
    if (milliseconds != INFINITE_WAIT && milliseconds != 0) {
        wait_start = std::chrono::steady_clock::now();
    }
    r = WAIT_TIMEOUT;
    if (pump && use_park) {
        r = ntsync::global().wait(
            &id, 1, /*wait_all=*/false,
            milliseconds < kPumpSliceMs ? milliseconds : kPumpSliceMs, tid,
            cancel_requested, blocked_ns);
    }
    if (r != WAIT_TIMEOUT) {
        // Satisfied (or failed) without parking.
    } else if (!pump) {
        r = ntsync::global().wait(
            &id, 1, /*wait_all=*/false, milliseconds, tid, cancel_requested,
            blocked_ns);
    } else if (milliseconds == INFINITE_WAIT) {
        for (;;) {
            if (m_shutdown.load(std::memory_order_acquire) ||
                (cancel_requested != nullptr &&
                 cancel_requested->load(std::memory_order_acquire))) {
                return false;
            }
            gui_arm();
            r = ntsync::global().wait(
                &id, 1, /*wait_all=*/false, probe_ms, tid,
                cancel_requested, blocked_ns);
            if (r != WAIT_TIMEOUT) break;
            gui_park(kParkCapMs);
        }
    } else {
        const auto deadline =
            wait_start + std::chrono::milliseconds(milliseconds);
        for (;;) {
            if (m_shutdown.load(std::memory_order_acquire) ||
                (cancel_requested != nullptr &&
                 cancel_requested->load(std::memory_order_acquire))) {
                return false;
            }
            const auto now = std::chrono::steady_clock::now();
            const u32 remaining = now >= deadline ? 0u
                : static_cast<u32>(std::chrono::duration_cast<
                      std::chrono::milliseconds>(deadline - now).count());
            const u32 slice =
                remaining < kPumpSliceMs ? remaining : kPumpSliceMs;
            gui_arm();
            r = ntsync::global().wait(
                &id, 1, /*wait_all=*/false, use_park ? 0u : slice, tid,
                cancel_requested, blocked_ns);
            if (r != WAIT_TIMEOUT) break;
            if (remaining == 0) break;
            gui_park(remaining < kParkCapMs ? remaining : kParkCapMs);
        }
    }
    // The probe that ended either loop follows the park that set expired().
    if (park_audit.expired() && r != WAIT_TIMEOUT && r != WAIT_FAILED) {
        note_missed_wakes(missed_wake_bit(MissedWakeSource::WaitedHandle),
                          "WaitForSingleObject", tid, /*primary_thread=*/true,
                          WakeGeneration::NotTracked, kParkCapMs);
    }
    return true;
}

// True when a local event/mutex/semaphore handle is now backed by a
// SharedSyncObject (DuplicateHandle into another process moved it).
bool SyncManager::wait_handle_moved_to_shared(Handle h) {
    bool moved_to_shared = false;
    {
        std::shared_lock<HostRwLock> lock(m_mutex);
        if (auto it = m_events.find(h); it != m_events.end()) {
            moved_to_shared = it->second->shared != nullptr;
        } else if (auto mi = m_mutexes.find(h); mi != m_mutexes.end()) {
            moved_to_shared = mi->second->shared != nullptr;
        } else if (auto si = m_semaphores.find(h); si != m_semaphores.end()) {
            moved_to_shared = si->second->shared != nullptr;
        }
    }
    return moved_to_shared;
}

u32 SyncManager::wait_for_single_object_impl(
    Handle h, u32 milliseconds, SyncTraceContext trace,
    const std::atomic<bool>* cancel_requested, u64* blocked_ns) {
    ThreadManager::refresh_current_thread_scheduling();
    if (m_shutdown.load(std::memory_order_acquire) ||
        (cancel_requested != nullptr &&
         cancel_requested->load(std::memory_order_acquire))) {
        return WAIT_FAILED;
    }
    if (h == NULL_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    const HandleEntry entry = m_handles.lookup(h);
    if (entry.type == HandleType::Pipe) {
        // A pipe handle is a waitable file object on Windows (its signaled
        // state follows I/O completion; pipe_client_death_probe
        // wait_handle=258). That state is not modelled yet.
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!WaitForSingleObject: waiting on a "
                                 "pipe handle (the file object's signaled state)\n");
        }
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    if ((entry.type == HandleType::Event || entry.type == HandleType::Mutex) &&
        !(entry.access & sync_access::SYNCHRONIZE)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return WAIT_FAILED;
    }
    trace_event_wait(h, milliseconds, trace);

    // -------------------------------------------------------------------------
    // Pseudohandles: GetCurrentThread() = -2 (0xFFFFFFFE).  A thread can never
    // wait on itself.
    // -------------------------------------------------------------------------
    if (h == 0xFFFFFFFE || h == 0xFFFFFFFF) {
        return wait_on_pseudo_handle(milliseconds, cancel_requested);
    }

    // VITREO_LOG_WAITS=1 announces unbounded waits before they park. A thread
    // blocked forever never reaches a completion log, so entry logging is the
    // only way to see which object a parked guest thread is waiting on.
    //
    // Only the FIRST unbounded wait per (thread, handle) is reported. Most
    // INFINITE waits are not parks at all -- they are poll loops whose object is
    // already signalled, and logging each one buried the interesting entries
    // under the full instruction trace.
    // What KIND of object is behind a handle, reported once per handle for any
    // wait -- timed or not. The INFINITE-only path below cannot answer this for
    // a handle that is waited on with a timeout, such as an object that paces a
    // loader through thousands of short timed waits, each satisfied early.
    log_wait_kind(h, milliseconds);

    const bool s_log_waits = switches::ntdll::log_waits.enabled();
    if (s_log_waits && milliseconds == INFINITE_WAIT) {
        log_infinite_wait_entry(h);
    }

    // Cross-process named sync object (event/mutex/semaphore): wait via the
    // shared-memory object so a peer in another host process can release us.
    const bool ipc_active = ipc::ipc_enabled();
    u64 resolved_local_nt_id = 0;
    if (ipc_active) {
        std::shared_ptr<ipc::SharedSyncObject> shared;
        std::string name;
        // All three object kinds carry a name; consulting only m_events made
        // every shared mutex/semaphore wait log as '', which reads like an
        // anonymous object being waited on. The kind matters too: a blocked
        // guest thread is diagnosable only if the log says which named object
        // it is parked on.
        const char* kind = "?";
        lookup_shared_wait_target(h, shared, name, kind, resolved_local_nt_id);
        if (shared) {
            return wait_shared_sync_object(shared.get(), name, kind,
                                           milliseconds, cancel_requested,
                                           blocked_ns);
        }
    }

    u64 nt_id = resolved_local_nt_id;
    if (!resolve_wait_nt_id(h, entry.type, milliseconds, nt_id)) return WAIT_FAILED;
    std::chrono::steady_clock::time_point wait_start;
    u32 r = WAIT_TIMEOUT;
    if (!wait_local_sync_object(nt_id, milliseconds, cancel_requested,
                                blocked_ns, wait_start, r)) {
        return WAIT_FAILED;
    }
    // A DuplicateHandle into another process moves a local event, mutex or
    // semaphore onto a SharedSyncObject and destroys its ntsync id, which
    // wakes this waiter with a failure. The HANDLE is still the same valid
    // object (Learn WaitForSingleObject: the wait ends only when it is
    // signaled or the interval elapses), so keep waiting on its new backing
    // for the time that is left.
    if (r == WAIT_FAILED && ipc_active &&
        m_handles.get_type(h) != HandleType::Thread &&
        m_handles.get_type(h) != HandleType::Process) {
        const bool moved_to_shared = wait_handle_moved_to_shared(h);
        if (moved_to_shared) {
            u32 remaining = INFINITE_WAIT;
            if (milliseconds != INFINITE_WAIT) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - wait_start).count();
                remaining = elapsed >= static_cast<long long>(milliseconds)
                    ? 0u : milliseconds - static_cast<u32>(elapsed);
            }
            return wait_for_single_object_impl(h, remaining, trace,
                                               cancel_requested, blocked_ns);
        }
    }
    // Translate ntsync codes to Win32.  Same values, but normalize WAIT_ABANDONED_0.
    if (r == ntsync::WAIT_ABANDONED_0) return WAIT_ABANDONED;
    return r;
}

void SyncManager::notify_waiters() {
    ntsync::global().notify_waiters();
}

bool SyncManager::is_waitable_sync_handle(Handle h) const {
    if (h == NULL_HANDLE || h == INVALID_HANDLE) return false;
    std::shared_lock<HostRwLock> lock(m_mutex);
    if (resolve_shared(h)) return true;
    if (resolve_nt_id(h) != 0) return true;
    if (m_handles.get_type(h) == HandleType::Thread) {
        auto* gt = m_handles.get_as<GuestThread>(h, HandleType::Thread);
        return gt != nullptr && gt->nt_id != 0;
    }
    if (m_handles.get_type(h) == HandleType::Process) {
        auto* po = static_cast<ipc::ProcessObject*>(
            m_handles.get(h, HandleType::Process));
        return po != nullptr && po->exit_event != 0;
    }
    return false;
}

u32 SyncManager::wait_for_multiple_objects_alertable(
    u32 count, const Handle* handles, bool wait_all, u32 milliseconds) {
    const bool infinite = milliseconds == INFINITE_WAIT;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(infinite ? 0 : milliseconds);
    const u64 apc_ev = apc_wait_object_for_current_thread();
    for (bool first_probe = true;; first_probe = false) {
        // A wait-all only observes the APC event and never consumes it, so
        // clear it before draining: what ends the wait is an APC queued
        // after this drain, not one it already delivered.
        if (wait_all) (void)ntsync::global().reset_event(apc_ev);
        if (try_drain_alertable_apcs()) return WAIT_IO_COMPLETION;
        u32 left = INFINITE_WAIT;
        if (!infinite) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                // A zero/elapsed timeout still tests the handles once
                // (Learn; handles_waits_probe wfmoex_any_0_alertable).
                if (!first_probe) return WAIT_TIMEOUT;
                left = 0;
            } else {
                left = static_cast<u32>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(deadline - now).count());
            }
        }
        // Wait-any parks on the APC event as one more object; wait-all
        // cannot (it would have to be signaled too) and takes it as the
        // wait's alert.
        const u32 ret = wait_all
            ? wait_for_multiple_objects(count, handles, true, left, 0, apc_ev)
            : wait_for_multiple_objects(count, handles, false, left, apc_ev);
        if (wait_all ? ret == WAIT_IO_COMPLETION : ret == WAIT_OBJECT_0 + count) {
            continue;
        }
        return ret;
    }
}

u32 SyncManager::wait_for_multiple_objects(u32 count, const Handle* handles,
                                            bool wait_all, u32 milliseconds,
                                            u64 extra_local_id,
                                            u64 alert_local_id) {
    ThreadManager::refresh_current_thread_scheduling();
    if (m_shutdown.load(std::memory_order_acquire)) {
        return WAIT_FAILED;
    }
    if (count == 0 || handles == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return WAIT_FAILED;
    }
    for (u32 i = 0; i < count; ++i) {
        log_wait_kind(handles[i], milliseconds);
        trace_event_wait(handles[i], milliseconds, {});
    }

    const u32 guest_count = count;
    const auto wait_start = std::chrono::steady_clock::now();
    std::vector<WaitEntry> entries(count);
    // As in wait_for_single_object_impl: a DuplicateHandle into another
    // process moves a local object onto shared backing and destroys the ntsync
    // id this wait named. The handle is still the same object, so the wait
    // goes on with the set's new backing for the time that is left. Each
    // retry has at least one more shared object than the last.
    const auto unless_moved = [&](u32 result) {
        if (result != WAIT_FAILED) return result;
        bool moved = false;
        for (u32 i = 0; i < guest_count && !moved; ++i) {
            moved = !entries[i].shared && wait_handle_moved_to_shared(handles[i]);
        }
        if (!moved) return result;
        u32 left = INFINITE_WAIT;
        if (milliseconds != INFINITE_WAIT) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - wait_start).count();
            left = elapsed >= static_cast<long long>(milliseconds)
                ? 0u : milliseconds - static_cast<u32>(elapsed);
        }
        return wait_for_multiple_objects(guest_count, handles, wait_all, left,
                                         extra_local_id, alert_local_id);
    };
    bool any_shared = false;
    bool any_local = false;
    {
        std::shared_lock<HostRwLock> lock(m_mutex);
        for (u32 i = 0; i < count; ++i) {
            Handle h = handles[i];
            if ((m_handles.get_type(h) == HandleType::Event ||
                 m_handles.get_type(h) == HandleType::Mutex) &&
                !(m_handles.get_access(h) & sync_access::SYNCHRONIZE)) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
                return WAIT_FAILED;
            }
            entries[i].shared = resolve_shared(h);
            if (entries[i].shared) {
                any_shared = true;
                continue;
            }
            if (m_handles.get_type(h) == HandleType::Thread) {
                auto* gt = m_handles.get_as<GuestThread>(h, HandleType::Thread);
                if (gt) entries[i].nt_id = gt->nt_id;
            } else if (m_handles.get_type(h) == HandleType::Process) {
                auto* po = static_cast<ipc::ProcessObject*>(
                    m_handles.get(h, HandleType::Process));
                if (po) entries[i].nt_id = po->exit_event;
            } else {
                entries[i].nt_id = resolve_nt_id(h);
            }
            if (entries[i].nt_id == 0) {
                set_last_error(error_codes::ERROR_INVALID_HANDLE);
                return WAIT_FAILED;
            }
            any_local = true;
        }
    }
    if (extra_local_id != 0) {
        WaitEntry extra;
        extra.nt_id = extra_local_id;
        entries.push_back(extra);
        count = static_cast<u32>(entries.size());
        any_local = true;
    }

    u32 tid = ThreadManager::get_current_thread_id_static();

    // One shared object: the thread parks on the object's own word. Several
    // have no word in common, and ipc::wait_set polls them; wait_mixed is
    // woken by whichever is signaled.
    if (any_shared && !any_local && alert_local_id == 0 && count == 1) {
        ipc::SharedSyncObject* object = entries[0].shared.get();
        return ipc::wait_set(&object, 1, wait_all, milliseconds, tid, &m_shutdown);
    }

    // Homogeneous local set: atomic ntsync wait.
    if (!any_shared) {
        std::vector<ntsync::ObjectId> ids;
        ids.reserve(count);
        for (const auto& e : entries) ids.push_back(e.nt_id);
        const u32 r = ntsync::global().wait(
            ids.data(), static_cast<u32>(ids.size()), wait_all, milliseconds,
            tid, &m_shutdown, nullptr, alert_local_id);
        return r == ntsync::WAIT_ALERTED ? WAIT_IO_COMPLETION : unless_moved(r);
    }

    // Several shared objects, a mixed local + SharedSyncObject set (common
    // after DuplicateHandle promotes a cross-process event while MsgWait/WFMO
    // still lists local thread and process handles), or shared with an alert.
    return unless_moved(wait_mixed(entries, wait_all, milliseconds, alert_local_id));
}

std::optional<u32> SyncManager::probe_mixed(
    const std::vector<WaitEntry>& entries, bool wait_all, u32 tid,
    bool& undone) {
    const u32 count = static_cast<u32>(entries.size());
    if (!wait_all) {
        for (u32 i = 0; i < count; ++i) {
            if (entries[i].shared) {
                const auto result = entries[i].shared->try_consume(tid);
                if (result != ipc::SyncConsumeResult::NotReady) {
                    return (result == ipc::SyncConsumeResult::Abandoned
                                ? WAIT_ABANDONED
                                : WAIT_OBJECT_0) + i;
                }
            } else {
                ntsync::ObjectId id = entries[i].nt_id;
                const u32 r = ntsync::global().wait(
                    &id, 1, false, 0, tid, &m_shutdown);
                if (r == ntsync::WAIT_ABANDONED_0) {
                    return WAIT_ABANDONED + i;
                }
                if (r == WAIT_OBJECT_0) return WAIT_OBJECT_0 + i;
                if (r == WAIT_FAILED) return WAIT_FAILED;
            }
        }
        return std::nullopt;
    }

    std::vector<ntsync::ObjectId> local_ids;
    local_ids.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        if (!entries[i].shared) local_ids.push_back(entries[i].nt_id);
    }
    // Learn: wait-all modifies no object until every one is signaled. Look
    // before taking: an undo is a state change that wakes every waiter of
    // the object, this one included, so consuming and undoing an unready
    // set would wake its own park (and a peer doing the same) forever.
    for (const auto& e : entries) {
        if (e.shared && !e.shared->would_satisfy(tid)) return std::nullopt;
    }
    if (!local_ids.empty() &&
        !ntsync::global().probe_all(local_ids.data(),
                                    static_cast<u32>(local_ids.size()), tid)) {
        return std::nullopt;
    }

    // Take the shared objects (undone on failure), then the local set
    // atomically; the look above held no lock, so either can still fail.
    std::vector<std::pair<u32, bool>> shared_acquired;
    auto undo_shared = [&] {
        for (const auto& [idx, was_abandoned] : shared_acquired) {
            entries[idx].shared->undo_consume(tid, was_abandoned);
        }
        undone = true;
    };
    for (u32 i = 0; i < count; ++i) {
        if (!entries[i].shared) continue;
        const auto result = entries[i].shared->try_consume(tid);
        if (result == ipc::SyncConsumeResult::NotReady) {
            undo_shared();
            return std::nullopt;
        }
        shared_acquired.emplace_back(
            i, result == ipc::SyncConsumeResult::Abandoned);
    }
    bool abandoned = false;
    for (const auto& [idx, was_abandoned] : shared_acquired) {
        abandoned = abandoned || was_abandoned;
    }
    if (!local_ids.empty()) {
        const u32 r = ntsync::global().wait(
            local_ids.data(), static_cast<u32>(local_ids.size()), true, 0,
            tid, &m_shutdown);
        if (r == WAIT_FAILED) {
            undo_shared();
            return WAIT_FAILED;
        }
        if (r == WAIT_TIMEOUT) {
            undo_shared();
            return std::nullopt;
        }
        abandoned = abandoned || r == ntsync::WAIT_ABANDONED_0;
    }
    // handles_waits_probe wfmo_all_abandoned_*: wait-all reports
    // WAIT_ABANDONED_0 itself, never + the mutex's index.
    return abandoned ? WAIT_ABANDONED : WAIT_OBJECT_0;
}

// macOS has no multi-address wait, so the thread parks on one WakeSlot that
// both backends wake: ntsync through a watch on the local objects and the
// alert, every SharedSyncObject (from any process) through its waiter table.
// Both registrations precede the first probe and the word is read before
// every probe, so a signal that lands after a probe changes the word and the
// park returns at once.
u32 SyncManager::wait_mixed(const std::vector<WaitEntry>& entries,
                            bool wait_all, u32 milliseconds,
                            u64 alert_local_id) {
    // A shared mutex whose owning process dies becomes acquirable (abandoned)
    // with no process left to signal it. Re-probe for that at the cadence
    // ipc::wait_set parks with.
    constexpr u64 kOwnerDeathRecheckNs = 50'000'000;
    // A wait some object cannot wake (no wake-page word, or a full waiter
    // table) re-probes on this bound instead of hanging.
    constexpr u64 kUnregisteredRecheckNs = 2'000'000;
    // After an undone wait-all attempt: the undo woke this park, so back off
    // briefly rather than re-probing in a loop against a racing consumer.
    constexpr auto kUndoBackoff = std::chrono::milliseconds(1);
    const u32 tid = ThreadManager::get_current_thread_id_static();
    const bool infinite = milliseconds == INFINITE_WAIT;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(infinite ? 0 : milliseconds);

    std::vector<ntsync::ObjectId> watched;
    for (const auto& e : entries) {
        if (!e.shared) watched.push_back(e.nt_id);
    }
    if (alert_local_id != 0) watched.push_back(alert_local_id);

    ipc::WakeSlot slot;
    ntsync::Manager::Waiter watch;
    std::vector<int> table_index(entries.size(), -1);
    struct Unregister {
        const std::vector<WaitEntry>& entries;
        ntsync::Manager::Waiter& watch;
        const std::vector<int>& table_index;
        const ipc::WakeSlot& slot;
        bool watching = false;
        ~Unregister() {
            if (watching) ntsync::global().unwatch(watch);
            for (usize i = 0; i < entries.size(); ++i) {
                if (table_index[i] >= 0) {
                    entries[i].shared->remove_waiter(table_index[i],
                                                     slot.offset());
                }
            }
        }
    } unregister{entries, watch, table_index, slot};
    if (!watched.empty()) {
        if (!ntsync::global().watch(watch, watched.data(),
                                    static_cast<u32>(watched.size()), tid,
                                    slot.word())) {
            return WAIT_FAILED;
        }
        unregister.watching = true;
    }
    bool every_object_wakes = slot.in_page();
    for (usize i = 0; i < entries.size() && slot.in_page(); ++i) {
        if (!entries[i].shared) continue;
        table_index[i] = entries[i].shared->add_waiter(slot.offset());
        if (table_index[i] < 0) every_object_wakes = false;
    }

    for (;;) {
        if (m_shutdown.load(std::memory_order_acquire)) return WAIT_FAILED;
        const u32 seen = slot.load();
        if (unregister.watching &&
            ntsync::global().watch_status(watch, &m_shutdown) == WAIT_FAILED) {
            return WAIT_FAILED;
        }
        bool undone = false;
        if (auto r = probe_mixed(entries, wait_all, tid, undone)) return *r;
        if (alert_local_id != 0 && ntsync::global().probe(alert_local_id, tid)) {
            return WAIT_IO_COMPLETION;
        }
        if (milliseconds == 0) return WAIT_TIMEOUT;

        u64 park_ns = 0;
        if (!infinite) {
            const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) return WAIT_TIMEOUT;
            park_ns = static_cast<u64>(left);
        }
        auto cap = [&park_ns](u64 bound) {
            if (park_ns == 0 || park_ns > bound) park_ns = bound;
        };
        if (!every_object_wakes) cap(kUnregisteredRecheckNs);
        for (const auto& e : entries) {
            if (e.shared && e.shared->held_by_other_process()) {
                cap(kOwnerDeathRecheckNs);
                break;
            }
        }
        if (undone) {
            std::this_thread::sleep_for(kUndoBackoff);
            continue;
        }
        u64 waited_for = 0;
        if (diagnostics::wait_trace::on()) [[unlikely]] {
            // Every shared object gets its name; the wait carries the first.
            for (const auto& e : entries) {
                const u64 key = e.shared ? e.shared->trace_key() : 0;
                if (waited_for == 0) waited_for = key;
            }
        }
        slot.park(seen, park_ns, waited_for);
    }
}

void SyncManager::begin_shutdown() {
    m_shutdown.store(true, std::memory_order_release);
    ntsync::global().notify_waiters();
    // Release waitable-timer workers parked on a deadline as well.
    m_waitable_timer_cv.notify_all();
    // Windows process termination ends threads blocked in condition-variable
    // waits too. This is an internal cancellation wake: do not advance the
    // guest-visible condition generation or consume/signal a guest object.
    std::shared_lock<HostRwLock> lock(m_mutex);
    for (const auto& [addr, condition] : m_condition_variables) {
        (void)addr;
        // Take each waiter's mutex before notifying, for the same reason the
        // wake_* paths bump the generation under it: m_shutdown is part of the
        // wait predicate, and a waiter that has already evaluated it as false
        // but has not yet parked would otherwise miss this notify and block
        // forever at teardown. Acquiring the mutex cannot deadlock here -- a
        // waiter only holds it across the predicate check and the park.
        {
            std::lock_guard<std::mutex> publish(condition->wait_mutex);
        }
        condition->cv.notify_all();
    }
}

} // namespace vitreo::winapi::ntdll
