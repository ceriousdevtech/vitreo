// SPDX-License-Identifier: LGPL-2.1-only

/// @file session_end.cpp
/// @brief WM_QUERYENDSESSION / WM_ENDSESSION for this process; see the header.

#include "winapi/user32/messages/session_end.hpp"

#include <cstdio>
#include <unistd.h>

namespace vitreo::winapi::inline user32 {

namespace {
// winuser.h
constexpr u32 WM_CLOSE_ = 0x0010;
constexpr u32 WM_QUERYENDSESSION_ = 0x0011;
constexpr u32 WM_ENDSESSION_ = 0x0016;
constexpr u64 ENDSESSION_CLOSEAPP_ = 0x00000001;
}  // namespace

void SessionEnd::start() {
    std::lock_guard lock(m_mutex);
    if (m_running || m_stop || !m_host.top_level_windows) return;
    if (m_thread.joinable()) m_thread.join();  // a finished, declined run
    m_running = true;
    m_thread = std::thread([this] {
        run();
        std::lock_guard done(m_mutex);
        m_running = false;
    });
}

void SessionEnd::stop() {
    std::thread worker;
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        worker = std::move(m_thread);
    }
    m_wake.notify_all();
    if (worker.joinable()) worker.join();
}

bool SessionEnd::stopped_within(std::chrono::milliseconds duration) {
    std::unique_lock lock(m_mutex);
    return m_wake.wait_for(lock, duration, [this] { return m_stop; });
}

void SessionEnd::run() {
    using clock = std::chrono::steady_clock;
    const auto answer_ms = static_cast<u32>(m_timing.answer.count());
    const std::vector<u32> windows = m_host.top_level_windows();
    std::fprintf(stderr, "[session-end] pid=%d: asking %zu window(s) to end\n",
                 static_cast<int>(::getpid()), windows.size());
    bool agreed = true;
    std::vector<u32> asked;
    for (const u32 hwnd : windows) {
        if (stopped_within(std::chrono::milliseconds(0))) return;
        const auto answer = m_host.send(hwnd, WM_QUERYENDSESSION_, 0, ENDSESSION_CLOSEAPP_, answer_ms);
        asked.push_back(hwnd);
        // Learn: the system stops asking at the first zero.
        if (answer && *answer == 0) {
            agreed = false;
            break;
        }
    }
    // Only an application the user can see may decline (Learn "Shutdown
    // Changes for Windows Vista").
    const bool ending = agreed || !m_host.has_visible_window();
    if (ending) asked = m_host.top_level_windows();
    for (const u32 hwnd : asked) {
        if (stopped_within(std::chrono::milliseconds(0))) return;
        (void)m_host.send(hwnd, WM_ENDSESSION_, ending ? 1 : 0, ENDSESSION_CLOSEAPP_, answer_ms);
    }
    if (!ending) {
        std::fprintf(stderr, "[session-end] pid=%d: declined\n", static_cast<int>(::getpid()));
        return;
    }
    const auto ended = clock::now();
    bool closed = false;
    constexpr auto kPoll = std::chrono::milliseconds(50);
    for (;;) {
        if (stopped_within(kPoll)) return;
        const auto elapsed = clock::now() - ended;
        const bool exiting = m_host.exiting();
        if (elapsed >= (exiting ? m_timing.exiting : m_timing.exit)) break;
        if (!closed && !exiting && elapsed >= m_timing.close) {
            closed = true;
            for (const u32 hwnd : m_host.top_level_windows()) m_host.post(hwnd, WM_CLOSE_);
        }
    }
    std::fprintf(stderr, "[session-end] pid=%d: still running; terminating\n",
                 static_cast<int>(::getpid()));
    m_host.terminate();
    if (stopped_within(m_timing.kill)) return;
    m_host.kill();
}

}  // namespace vitreo::winapi::inline user32
