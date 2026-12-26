// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file session_end.hpp
/// @brief Ends this guest process the way Windows ends an application it
///        needs gone: WM_QUERYENDSESSION, WM_ENDSESSION, then termination.
///
/// Learn "WM_QUERYENDSESSION", "WM_ENDSESSION", "Guidelines for Applications"
/// (Restart Manager) and "Shutdown Changes for Windows Vista":
///   * every top-level window gets WM_QUERYENDSESSION(0, ENDSESSION_CLOSEAPP),
///     then WM_ENDSESSION with the result; each has 5 s to answer;
///   * an application with no visible window cannot decline;
///   * after WM_ENDSESSION(TRUE) returns the process may be ended at any
///     time, and need not call DestroyWindow or PostQuitMessage itself. One
///     that does not exit is sent WM_CLOSE, then terminated.

#include <vitreo/common.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace vitreo::winapi::inline user32 {

class SessionEnd {
public:
    struct Host {
        /// Top-level windows of this process, hidden ones included.
        std::function<std::vector<u32>()> top_level_windows;
        /// SendMessageTimeout(SMTO_ABORTIFHUNG); nullopt: no answer.
        std::function<std::optional<u64>(u32 hwnd, u32 msg, u64 wparam, u64 lparam, u32 timeout_ms)> send;
        std::function<void(u32 hwnd, u32 msg)> post;
        /// The process shows a window: it may decline.
        std::function<bool()> has_visible_window;
        /// The guest has begun to exit (PostQuitMessage, ExitProcess).
        std::function<bool()> exiting;
        /// TerminateProcess(self), leaving time for the host's own shutdown.
        std::function<void()> terminate;
        /// The host's shutdown did not finish either.
        std::function<void()> kill;
    };
    struct Timing {
        std::chrono::milliseconds answer{5000};   ///< per message (Learn: 5 s)
        std::chrono::milliseconds close{2000};    ///< WM_ENDSESSION -> WM_CLOSE
        std::chrono::milliseconds exit{5000};     ///< WM_ENDSESSION -> terminate
        std::chrono::milliseconds exiting{30000}; ///< the same, once it is exiting (Learn RmShutdown: 30 s)
        std::chrono::milliseconds kill{10000};    ///< terminate -> kill
    };

    SessionEnd() = default;
    ~SessionEnd() { stop(); }
    SessionEnd(const SessionEnd&) = delete;
    SessionEnd& operator=(const SessionEnd&) = delete;

    void set_host(Host host) { m_host = std::move(host); }
    void set_timing(Timing timing) { m_timing = timing; }

    /// Runs the sequence on its own thread. A second call while one runs
    /// does nothing.
    void start();
    /// The process is shutting down: ends the sequence and joins it. Release
    /// synchronous sends (MessageQueue::begin_shutdown) first.
    void stop();

private:
    void run();
    /// True when stop() was called within @p duration.
    bool stopped_within(std::chrono::milliseconds duration);

    Host m_host;
    Timing m_timing;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
    bool m_running{};
    bool m_stop{};
};

}  // namespace vitreo::winapi::inline user32
