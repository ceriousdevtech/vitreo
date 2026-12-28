#pragma once
/// @file diag_flags.hpp
/// @brief Opt-in windowing/input diagnostic switches, read from the environment once.
///
/// Each switch is process-immutable: the environment variable is read on first
/// use and the answer is cached for the life of the process. Presence of the
/// variable (any value, including empty) enables the diagnostic, exactly as the
/// scattered `std::getenv(NAME) != nullptr` checks this replaces did. Function-
/// local statics keep the read independent of static-initialization order, and
/// the accessors are cheap enough for per-message hot paths.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include <unistd.h>
#include "core/base/diag_switches.hpp"

namespace vitreo::windowing::diag {

/// VITREO_INPUT_DIAG: trace native input translation, queueing and dispatch.
/// The marker file /tmp/vitreo-input-diag enables it too: a guest launched
/// by a store client is several re-execs from the shell and does not
/// reliably inherit the environment (same reason as /tmp/vitreo-d3d11-diag).
[[nodiscard]] inline bool input_diag() noexcept {
    static const bool v = (std::getenv("VITREO_INPUT_DIAG") != nullptr) ||
                          ::access("/tmp/vitreo-input-diag", F_OK) == 0;
    return v;
}

/// The marker file /tmp/vitreo-window-log: one "[window]" line on stderr for
/// each new place, size and style of a top-level window, each change of the
/// active window and of the display mode, and each way into and out of a
/// Space. Unlike the other switches it is looked for again every second, so
/// it can be made and removed while a guest runs.
[[nodiscard]] inline bool window_log() noexcept {
    static std::atomic<std::int64_t> looked{-1};
    static std::atomic<bool> on{false};
    const std::int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (looked.exchange(now, std::memory_order_relaxed) != now)
        on.store(::access("/tmp/vitreo-window-log", F_OK) == 0, std::memory_order_relaxed);
    return on.load(std::memory_order_relaxed);
}

/// Prints one window_log line: milliseconds, then the text.
template <typename... Args>
void window_log_line(const char* format, Args... args) noexcept {
    char text[320];
    std::snprintf(text, sizeof text, format, args...);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::fprintf(stderr, "[window] %lld.%03lld %s\n", static_cast<long long>(now / 1000 % 100000),
                 static_cast<long long>(now % 1000), text);
}

/// VITREO_FOCUS_DIAG: trace key/active window and focus transitions.
[[nodiscard]] inline bool focus_diag() noexcept {
    static const bool v = switches::diag::focus_diag.enabled();
    return v;
}

/// VITREO_WIN_DIAG: trace window and control lifecycle and notifications.
[[nodiscard]] inline bool win_diag() noexcept {
    static const bool v = (std::getenv("VITREO_WIN_DIAG") != nullptr);
    return v;
}

/// VITREO_WINDOW_DIAG: trace SetWinEventHook registration and WinEvent delivery.
[[nodiscard]] inline bool window_diag() noexcept {
    static const bool v = switches::diag::window_diag.enabled();
    return v;
}

/// VITREO_MSG_PUMP_DIAG: trace MsgWaitForMultipleObjectsEx waits and pump wakeups.
[[nodiscard]] inline bool msg_pump_diag() noexcept {
    static const bool v = switches::diag::msg_pump_diag.enabled();
    return v;
}

/// VITREO_ENABLE_DIAG_LOGS: enable the verbose button/window-show bridge logs.
[[nodiscard]] inline bool diag_logs() noexcept {
    static const bool v = (std::getenv("VITREO_ENABLE_DIAG_LOGS") != nullptr);
    return v;
}

}  // namespace vitreo::windowing::diag
