// SPDX-License-Identifier: LGPL-2.1-only

/// @file timer_queue.cpp
/// @brief Timer queues and timer-queue timers.
///
/// CreateTimerQueue, CreateTimerQueueTimer, ChangeTimerQueueTimer,
/// DeleteTimerQueueTimer, DeleteTimerQueue and DeleteTimerQueueEx
/// (threadpoollegacyapiset.h).

#include "ipc/process_registry.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/thread_context.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/common/thread_times_oracle.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <random>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// ---------------------------------------------------------------------------
// Timer-queue timers. CreateTimerQueueTimer arms a one-shot or periodic
// callback. Left as a missing-export stub the call returns 0xFFFFFFFF and
// no timer ever fires.
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/threadpoollegacyapiset/
// Behaviour Learn leaves open is measured by s4_threadpool_probe (x86 == x64):
//  - ChangeTimerQueueTimer re-arms from now with the new DueTime and Period
//    (ctqt_change_far_to_near, ctqt_change_periodic); on an expired one-shot
//    it returns TRUE and changes nothing (ctqt_change_expired_oneshot).
//  - DeleteTimerQueueTimer / DeleteTimerQueueEx with INVALID_HANDLE_VALUE
//    wait for running callbacks and return TRUE; with NULL or an event while
//    a callback runs they return FALSE / ERROR_IO_PENDING, and the event is
//    set only after the callback returns (dtqt_*_while_running,
//    dtqex_null_while_running).
// ---------------------------------------------------------------------------

namespace {
constexpr u32 WT_EXECUTEINTIMERTHREAD = 0x00000020u;
constexpr u32 WT_EXECUTEONLYONCE = 0x00000008u;
}  // namespace

// HANDLE CreateTimerQueue(void)
void Kernel32ExtManager::impl_CreateTimerQueue(Marshaler& m) {
    // A queue is the set of timers created against it; it needs no backing
    // object beyond its handle value, which DeleteTimerQueueEx matches.
    const u32 handle = 0xFD000000u + m_timer_queue_counter.fetch_add(1) + 1;
    m.set_return(handle);
}

bool Kernel32ExtManager::reap_callback_threads(std::vector<Handle>& threads) {
    bool running = false;
    if (m_thread_manager == nullptr) return false;
    for (auto it = threads.begin(); it != threads.end();) {
        const auto code = m_thread_manager->get_exit_code(*it);
        if (code.is_ok() && code.value() == STILL_ACTIVE) {
            running = true;
            ++it;
        } else {
            m_thread_manager->close_thread_handle(*it);
            it = threads.erase(it);
        }
    }
    return running;
}

// BOOL CreateTimerQueueTimer(PHANDLE, HANDLE Queue, WAITORTIMERCALLBACK,
//                            PVOID Param, DWORD DueTime, DWORD Period, ULONG Flags)
void Kernel32ExtManager::impl_CreateTimerQueueTimer(Marshaler& m) {
    const GuestAddr phNewTimer = m.arg_ptr(0);
    const u32 queue = static_cast<u32>(m.arg(1));
    const GuestAddr callback = m.arg_ptr(2);
    const GuestAddr parameter = m.arg_ptr(3);
    const u32 due_time = m.arg32(4);
    const u32 period = m.arg32(5);
    const u32 flags = m.arg32(6);

    if (callback == 0 || phNewTimer == 0 || !m_thread_manager || !m_sync_manager) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const u32 handle = 0xFC000000u + m_timer_queue_counter.fetch_add(1) + 1;
    auto state = std::make_shared<TimerQueueTimerState>();
    state->queue = queue;
    state->once = (flags & WT_EXECUTEONLYONCE) != 0;
    state->in_timer_thread = (flags & WT_EXECUTEINTIMERTHREAD) != 0;
    state->period_ms = state->once ? 0u : period;
    state->due = std::chrono::steady_clock::now() + std::chrono::milliseconds(due_time);
    const auto write_result = m.cpu_is_64bit()
        ? m_memory.write_u64(phNewTimer, handle)
        : m_memory.write_u32(phNewTimer, handle);
    if (write_result.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_timer_queue_mutex);
        m_timer_queue_timers[handle] = state;
    }

    ThreadManager* threads = m_thread_manager;
    SyncManager* sync = m_sync_manager;
    std::thread worker([this, threads, sync, callback, parameter, state]() {
        std::unique_lock<std::mutex> lock(state->mutex);
        while (!state->deleted && !m_shutdown.load(std::memory_order_acquire)) {
            if (state->expired_oneshot) {
                state->cv.wait(lock);
                continue;
            }
            const u64 generation = state->generation;
            const auto due = state->due;
            if (std::chrono::steady_clock::now() < due) {
                state->cv.wait_until(lock, due);
                continue;
            }
            if (generation != state->generation) continue;
            if (state->period_ms != 0) {
                state->due = std::chrono::steady_clock::now() +
                             std::chrono::milliseconds(state->period_ms);
            } else {
                state->expired_oneshot = true;
            }
            (void)reap_callback_threads(state->callback_threads);
            // WAITORTIMERCALLBACK(Parameter, TimerOrWaitFired = TRUE).
            u32 tid = 0;
            const Handle th = threads->create_thread(0, callback, parameter, 0,
                                                     &tid, /*fired=*/1u);
            if (th == INVALID_HANDLE || th == 0) continue;
            state->callback_threads.push_back(th);
            lock.unlock();
            threads->run_async(tid, callback, parameter, 1u, 0, 2);
            if (state->in_timer_thread) {
                // WT_EXECUTEINTIMERTHREAD: the timer's own thread runs the
                // callback, so the next expiry waits for it to return.
                (void)sync->wait_for_single_object(th, INFINITE_WAIT);
            }
            lock.lock();
        }
        // Deleted: drain the callbacks, then report completion.
        std::vector<Handle> pending = std::move(state->callback_threads);
        const Handle completion = state->completion_event;
        lock.unlock();
        for (const Handle th : pending) {
            if (!m_shutdown.load(std::memory_order_acquire)) {
                (void)sync->wait_for_single_object(th, INFINITE_WAIT);
            }
            threads->close_thread_handle(th);
        }
        if (!m_shutdown.load(std::memory_order_acquire) &&
            completion != NULL_HANDLE && completion != INVALID_HANDLE) {
            (void)sync->set_event(completion);
        }
        lock.lock();
        state->finished = true;
        state->cv.notify_all();
        lock.unlock();
        threads->note_host_thread_done();
    });
    threads->track_host_thread(std::move(worker));
    m.set_return(1);
}

// BOOL ChangeTimerQueueTimer(HANDLE Queue, HANDLE Timer, ULONG DueTime, ULONG Period)
void Kernel32ExtManager::impl_ChangeTimerQueueTimer(Marshaler& m) {
    const u32 timer = static_cast<u32>(m.arg(1));
    const u32 due_time = m.arg32(2);
    const u32 period = m.arg32(3);
    std::shared_ptr<TimerQueueTimerState> state;
    {
        std::lock_guard<std::mutex> lock(m_timer_queue_mutex);
        auto it = m_timer_queue_timers.find(timer);
        if (it != m_timer_queue_timers.end()) state = it->second;
    }
    if (!state) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        // Learn: an expired one-shot timer is not updated (and the call
        // still succeeds: ctqt_change_expired_oneshot ok=1).
        if (!state->expired_oneshot) {
            state->due = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(due_time);
            state->period_ms = state->once ? 0u : period;
            ++state->generation;
        }
    }
    state->cv.notify_all();
    m.set_return(1);
}

bool Kernel32ExtManager::delete_timer_state(
    const std::shared_ptr<TimerQueueTimerState>& state, Handle completion,
    bool& io_pending) {
    std::unique_lock<std::mutex> lock(state->mutex);
    const bool running = reap_callback_threads(state->callback_threads);
    state->deleted = true;
    if (completion != INVALID_HANDLE) state->completion_event = completion;
    state->cv.notify_all();
    if (completion == INVALID_HANDLE) {
        // Blocking delete: wait for the timer thread to drain its callbacks.
        state->cv.wait(lock, [&] {
            return state->finished || m_shutdown.load(std::memory_order_acquire);
        });
        return true;
    }
    io_pending = io_pending || running;
    return true;
}

// BOOL DeleteTimerQueueTimer(HANDLE Queue, HANDLE Timer, HANDLE CompletionEvent)
void Kernel32ExtManager::impl_DeleteTimerQueueTimer(Marshaler& m) {
    const u32 timer = static_cast<u32>(m.arg(1));
    const auto completion = static_cast<Handle>(m.arg(2));
    std::shared_ptr<TimerQueueTimerState> state;
    {
        std::lock_guard<std::mutex> lock(m_timer_queue_mutex);
        auto it = m_timer_queue_timers.find(timer);
        if (it != m_timer_queue_timers.end()) {
            state = it->second;
            m_timer_queue_timers.erase(it);
        }
    }
    if (!state) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    bool io_pending = false;
    (void)delete_timer_state(state, completion, io_pending);
    if (io_pending) {
        set_last_error(error_codes::ERROR_IO_PENDING);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL DeleteTimerQueueEx(HANDLE TimerQueue, HANDLE CompletionEvent)
void Kernel32ExtManager::impl_DeleteTimerQueueEx(Marshaler& m) {
    const u32 queue = static_cast<u32>(m.arg(0));
    const auto completion = static_cast<Handle>(m.arg(1));
    std::vector<std::shared_ptr<TimerQueueTimerState>> timers;
    {
        std::lock_guard<std::mutex> lock(m_timer_queue_mutex);
        for (auto it = m_timer_queue_timers.begin(); it != m_timer_queue_timers.end();) {
            if (it->second->queue == queue) {
                timers.push_back(it->second);
                it = m_timer_queue_timers.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Every timer of the queue is deleted with the same completion rule; an
    // event given here is set once the last of them has drained.
    bool io_pending = false;
    const Handle per_timer = completion == INVALID_HANDLE ? INVALID_HANDLE : NULL_HANDLE;
    for (const auto& state : timers) {
        (void)delete_timer_state(state, per_timer, io_pending);
    }
    if (completion != NULL_HANDLE && completion != INVALID_HANDLE && m_sync_manager) {
        if (!io_pending) {
            (void)m_sync_manager->set_event(completion);
        } else {
            SyncManager* sync = m_sync_manager;
            ThreadManager* threads = m_thread_manager;
            std::thread waiter([this, sync, threads, timers, completion] {
                for (const auto& state : timers) {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->cv.wait(lock, [&] {
                        return state->finished || m_shutdown.load(std::memory_order_acquire);
                    });
                }
                if (!m_shutdown.load(std::memory_order_acquire)) {
                    (void)sync->set_event(completion);
                }
                threads->note_host_thread_done();
            });
            threads->track_host_thread(std::move(waiter));
        }
    }
    if (io_pending) {
        set_last_error(error_codes::ERROR_IO_PENDING);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL DeleteTimerQueue(HANDLE TimerQueue): DeleteTimerQueueEx(TimerQueue,
// NULL) per Learn.
void Kernel32ExtManager::impl_DeleteTimerQueue(Marshaler& m) {
    const u32 queue = static_cast<u32>(m.arg(0));
    std::vector<std::shared_ptr<TimerQueueTimerState>> timers;
    {
        std::lock_guard<std::mutex> lock(m_timer_queue_mutex);
        for (auto it = m_timer_queue_timers.begin(); it != m_timer_queue_timers.end();) {
            if (it->second->queue == queue) {
                timers.push_back(it->second);
                it = m_timer_queue_timers.erase(it);
            } else {
                ++it;
            }
        }
    }
    bool io_pending = false;
    for (const auto& state : timers) {
        (void)delete_timer_state(state, NULL_HANDLE, io_pending);
    }
    if (io_pending) {
        set_last_error(error_codes::ERROR_IO_PENDING);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
