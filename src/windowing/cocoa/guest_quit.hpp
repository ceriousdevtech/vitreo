// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file guest_quit.hpp
/// @brief What one process of an application does after Dock Quit / Cmd+Q.
///
/// Windows has no "quit this application" request. Two contracts together
/// say what one means:
///   * WM_CLOSE (Learn "WM_CLOSE message") asks a window the user can see to
///     close. The application may prompt, and may decline. It is never sent
///     to a window the application keeps hidden: that window is an
///     implementation detail (a tray icon's or an IPC endpoint's owner), and
///     destroying it breaks an application that stays resident.
///   * WM_QUERYENDSESSION / WM_ENDSESSION with ENDSESSION_CLOSEAPP (Learn
///     "Guidelines for Applications", Restart Manager) tell an application
///     that it must exit. That is what ends one that closed its windows into
///     the notification area, or a helper with no window at all.
/// So the visible windows are closed first, and only an application (every
/// process under one Dock tile) with no window left goes on to the second
/// step. A window that is still there means the application declined; the
/// quit is then over and nothing is forced.
///
/// Pure state: the caller supplies the clock and the windows.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace vitreo::windowing {

class GuestQuit {
public:
    /// An answered WM_CLOSE that leaves the window up this long, with no
    /// prompt open, declined it (the system's own hung-window limit).
    static constexpr std::uint64_t kDeclineMs = 5000;
    /// No window for this long: the application is not between two windows,
    /// and it did not simply exit. Covers the peers' 1 s announcements.
    static constexpr std::uint64_t kWindowlessMs = 2500;

    struct Window {
        std::uint32_t hwnd{};
        bool enabled{true};
    };
    struct Input {
        std::uint64_t now_ms{};
        /// This process's windows the user can see, in a stable order.
        std::vector<Window> windows;
        /// Another process under the same Dock tile still shows a window.
        bool peer_has_window{};
        /// A native modal panel (MessageBox) of this process is open.
        bool native_prompt{};
    };
    struct Output {
        std::vector<std::uint32_t> close;  ///< post WM_CLOSE to these
        bool declined{};                   ///< the quit is over; stay running
        bool end_session{};                ///< ask the process to exit
    };

    [[nodiscard]] bool active() const noexcept { return m_active; }
    void cancel() noexcept { m_active = false; }

    /// @p windows: those the user can see now. Only these are asked to close;
    /// a window that appears later is the application's answer (a prompt).
    void begin(std::uint64_t now_ms, const std::vector<Window>& windows) {
        m_active = true;
        m_to_close.clear();
        m_last_seen.clear();
        for (const Window& window : windows) {
            m_to_close.push_back(window.hwnd);
            m_last_seen.push_back(window.hwnd);
        }
        m_changed_ms = now_ms;
        m_windowless_since.reset();
    }

    [[nodiscard]] Output tick(const Input& in) {
        Output out;
        if (!m_active) return out;
        std::vector<std::uint32_t> seen;
        bool prompting = in.native_prompt;
        for (const Window& window : in.windows) {
            seen.push_back(window.hwnd);
            // A disabled window has a modal dialog in front of it: the user
            // is being asked, for as long as it takes.
            if (!window.enabled) {
                prompting = true;
                continue;
            }
            const auto wanted = std::find(m_to_close.begin(), m_to_close.end(), window.hwnd);
            if (wanted == m_to_close.end()) continue;
            m_to_close.erase(wanted);
            out.close.push_back(window.hwnd);
        }
        if (prompting || !out.close.empty() || seen != m_last_seen) m_changed_ms = in.now_ms;
        m_last_seen = std::move(seen);

        if (!m_last_seen.empty() || in.native_prompt) {
            m_windowless_since.reset();
            if (in.now_ms - m_changed_ms >= kDeclineMs) {
                m_active = false;
                out.declined = true;
            }
            return out;
        }
        if (in.peer_has_window) {
            m_windowless_since.reset();
            return out;
        }
        if (!m_windowless_since) m_windowless_since = in.now_ms;
        if (in.now_ms - *m_windowless_since >= kWindowlessMs) {
            m_active = false;
            out.end_session = true;
        }
        return out;
    }

private:
    bool m_active{};
    std::vector<std::uint32_t> m_to_close;
    std::vector<std::uint32_t> m_last_seen;
    std::uint64_t m_changed_ms{};
    std::optional<std::uint64_t> m_windowless_since;
};

}  // namespace vitreo::windowing
