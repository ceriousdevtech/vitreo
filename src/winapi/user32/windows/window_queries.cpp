// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_queries.cpp
/// @brief Window lookup, enumeration and identity queries.
///
/// FindWindowExA/W and the matching rules behind FindWindow; EnumWindows,
/// EnumThreadWindows and EnumChildWindows; and the per-window questions
/// IsWindow, IsChild, IsWindowEnabled, IsHungAppWindow and
/// GetWindowThreadProcessId.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/base/diag_switches.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"
#include "vitreo/case_fold.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

// ---------- Window queries ----------

void User32ExtManager::impl_FindWindowExA(Marshaler& m) {
    find_window_ex_impl(m, true);
}

void User32ExtManager::impl_FindWindowExW(Marshaler& m) {
    find_window_ex_impl(m, false);
}

// ---------------------------------------------------------------------------
// FindWindow(A/W) and FindWindowEx(A/W).
//
// Contract: Learn FindWindowW / FindWindowExW. FindWindow searches top-level
// windows only (measured, s1win_api_probe findwindoww_child_not_found), in
// Z order; class and title compare case-insensitively (findwindowa_case); a
// NULL class or title matches any window while an empty title matches only
// an untitled window. FindWindowEx searches the direct children of
// hwndParent after hwndChildAfter; a NULL parent searches the top-level
// windows and then the message-only windows (findwindowexw_msgonly_via_null),
// HWND_MESSAGE only the message-only windows; an invalid parent is
// ERROR_INVALID_WINDOW_HANDLE; a hwndChildAfter that is not a child finds
// nothing. A miss leaves the last error untouched.
// ---------------------------------------------------------------------------

namespace {

/// FindWindow folds class names and titles ASCII only (case_domains_probe
/// "findwindow_class", "findwindow_title").
bool iequals_ci(std::wstring_view a, std::wstring_view b) {
    return ascii_iequals(a, b);
}

} // namespace

void User32ExtManager::find_window_impl(Marshaler& m, bool ex, bool ansi) {
    const auto parent = ex ? static_cast<windowing::HWND>(m.arg(0)) : windowing::NULL_HWND;
    const auto child_after = ex ? static_cast<windowing::HWND>(m.arg(1)) : windowing::NULL_HWND;
    const GuestAddr cls_ptr = m.arg_ptr(ex ? 2 : 0);
    const GuestAddr title_ptr = m.arg_ptr(ex ? 3 : 1);

    std::optional<std::wstring> cls_name;
    std::optional<ATOM> cls_atom;
    std::optional<std::wstring> title;
    if (cls_ptr != 0 && cls_ptr < 0x10000) {
        cls_atom = static_cast<ATOM>(cls_ptr);
    } else if (cls_ptr != 0) {
        auto r = ansi ? m.read_ansi_string(cls_ptr) : m.read_wide_string(cls_ptr);
        cls_name = !r.is_ok() ? std::wstring{}
                   : ansi     ? ansi_text::text_from_acp(r.value())
                              : utf8_to_wstring(r.value());
    }
    if (title_ptr != 0) {
        auto r = ansi ? m.read_ansi_string(title_ptr) : m.read_wide_string(title_ptr);
        title = !r.is_ok() ? std::wstring{}
                : ansi     ? ansi_text::text_from_acp(r.value())
                           : utf8_to_wstring(r.value());
    }

    auto matches = [&](windowing::HWND hwnd) -> bool {
        const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
        if (!win) {
            // Another process's top-level window, matched on what its owner
            // published.
            const auto identity = ipc::hwnd_registry_identity(static_cast<u32>(hwnd));
            if (!identity) return false;
            if (cls_atom) {
                const auto attrs = ipc::hwnd_registry_attributes(static_cast<u32>(hwnd));
                if (!attrs || static_cast<ATOM>(attrs->class_atom) != *cls_atom) return false;
            } else if (cls_name &&
                       !iequals_ci(utf8_to_wstring(identity->class_name), *cls_name)) {
                return false;
            }
            return !title || iequals_ci(utf8_to_wstring(identity->title), *title);
        }
        if (cls_atom) {
            const WindowClassData* cls = window_class(*win);
            const ATOM atom = cls ? cls->atom : static_cast<ATOM>(win->class_atom);
            if (atom != *cls_atom) return false;
        } else if (cls_name && !iequals_ci(window_class_name(hwnd, *win), *cls_name)) {
            return false;
        }
        if (title && !iequals_ci(win->title, *title)) return false;
        return true;
    };

    std::vector<windowing::HWND> candidates;
    if (!ex || parent == windowing::NULL_HWND || parent == windowing::HWND_DESKTOP) {
        candidates = desktop_top_level_windows();
        if (ex && parent == windowing::NULL_HWND) {
            const auto msg = m_hwnd_mgr.message_only_windows();
            candidates.insert(candidates.end(), msg.begin(), msg.end());
        }
    } else if (parent == windowing::HWND_MESSAGE) {
        candidates = m_hwnd_mgr.message_only_windows();
    } else if (m_hwnd_mgr.is_valid(parent)) {
        candidates = m_hwnd_mgr.enum_children(parent);
    } else {
        if (!ipc::hwnd_registry_is_window(static_cast<u32>(parent))) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        }
        m.set_return(0u);
        return;
    }

    usize start = 0;
    if (child_after != windowing::NULL_HWND) {
        auto it = std::find(candidates.begin(), candidates.end(), child_after);
        if (it == candidates.end()) {
            m.set_return(0u);
            return;
        }
        start = static_cast<usize>(it - candidates.begin()) + 1;
    }
    for (usize i = start; i < candidates.size(); ++i) {
        if (matches(candidates[i])) {
            VITREO_TRACE("[user32_ext] FindWindow%s%c -> 0x%x\n", ex ? "Ex" : "",
                         ansi ? 'A' : 'W', candidates[i]);
            m.set_return(static_cast<u64>(candidates[i]));
            return;
        }
    }

    // Not in this process. Win32 FindWindow searches the whole desktop, and
    // Vitreo runs each guest process as its own host process, so a peer's
    // top-level window is invisible to the local table. A program waiting on
    // another process's window POLLS, so a miss that can never resolve
    // becomes an unbounded wait rather than an error.
    const bool top_level_search =
        !ex || parent == windowing::NULL_HWND || parent == windowing::HWND_DESKTOP;
    if (top_level_search && child_after == windowing::NULL_HWND && !cls_atom &&
        ((cls_name && !cls_name->empty()) || (title && !title->empty()))) {
        const auto peer = ipc::hwnd_registry_find_window(
            cls_name ? wstring_to_utf8(*cls_name) : std::string{},
            title ? wstring_to_utf8(*title) : std::string{});
        if (peer.has_value() && (peer->parent_hwnd == 0 ||
                                 peer->parent_hwnd == windowing::HWND_DESKTOP)) {
            m.set_return(static_cast<u64>(peer->hwnd));
            return;
        }
    }
    m.set_return(0u);
}

void User32ExtManager::find_window_ex_impl(Marshaler& m, bool ansi) {
    find_window_impl(m, /*ex=*/true, ansi);
}

std::vector<windowing::HWND> User32ExtManager::desktop_top_level_windows() const {
    // The desktop's top-level windows are one list for every process on it:
    // EnumWindows, GetTopWindow(NULL), GetWindow(GW_HWNDNEXT) and
    // FindWindowEx(NULL, after, ...) all walk it in Z order and all reach
    // another process's windows (measured on Windows 11 against a running
    // game from a second process).
    const std::vector<windowing::HWND> own = m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP);
    const std::unordered_set<u32> owned(own.begin(), own.end());
    const u32 self_pid = static_cast<u32>(::getpid());
    std::vector<u32> peers;
    for (const auto& entry : ipc::hwnd_registry_enumerate()) {
        // A top-level window is published with the desktop as its parent.
        const bool is_top = entry.parent_hwnd == 0 ||
                            entry.parent_hwnd == windowing::HWND_DESKTOP;
        if (is_top && entry.owner_host_pid != self_pid && !owned.contains(entry.hwnd)) {
            peers.push_back(entry.hwnd);
        }
    }
    if (peers.empty()) return own;

    const std::unordered_set<u32> peer_set(peers.begin(), peers.end());
    const std::vector<u32> order = ipc::hwnd_registry_top_level_order();
    const std::unordered_set<u32> placed(order.begin(), order.end());
    std::vector<windowing::HWND> top_level;
    top_level.reserve(own.size() + peers.size());
    // This process's list decides the order among its own windows; one that is
    // not on the desktop's list yet stands directly above the next that is.
    auto next = own.begin();
    for (const u32 hwnd : order) {
        if (peer_set.contains(hwnd)) {
            top_level.push_back(static_cast<windowing::HWND>(hwnd));
        } else if (owned.contains(hwnd)) {
            while (next != own.end() && !placed.contains(static_cast<u32>(*next))) {
                top_level.push_back(*next++);
            }
            if (next != own.end()) top_level.push_back(*next++);
        }
    }
    top_level.insert(top_level.end(), next, own.end());
    for (const u32 hwnd : peers) {
        if (!placed.contains(hwnd)) top_level.push_back(static_cast<windowing::HWND>(hwnd));
    }
    return top_level;
}

void User32ExtManager::impl_EnumWindows(Marshaler& m) {
    // BOOL WINAPI EnumWindows(WNDENUMPROC lpEnumFunc, LPARAM lParam);
    impl_EnumWindows_values(m, m.arg_ptr(0), m.arg(1));
}

void User32ExtManager::impl_EnumWindows_values(Marshaler& m, GuestAddr enum_proc,
                                               u64 lparam) {

    if (enum_proc == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    // Snapshot all top-level windows on the screen (Learn: system-wide, not
    // just this process).
    const std::vector<windowing::HWND> top_level = desktop_top_level_windows();
    bool is_64bit = m.cpu_is_64bit();
    static const bool window_diag_on = switches::diag::window_diag.enabled();
    if (window_diag_on) {
        std::fprintf(stderr, "[window-diag] EnumWindows count=%zu\n",
                     top_level.size());
        for (const auto hwnd : top_level) {
            const auto* window = m_hwnd_mgr.find(hwnd);
            if (window == nullptr) continue;
            std::fprintf(
                stderr,
                "[window-diag] hwnd=0x%x visible=%u minimized=%u "
                "rect=(%d,%d,%d,%d) style=0x%x ex=0x%x\n",
                hwnd, window->visible ? 1u : 0u,
                window->minimized ? 1u : 0u, window->rect.left,
                window->rect.top, window->rect.right, window->rect.bottom,
                window->style, window->ex_style);
        }
    }

    for (auto hwnd : top_level) {
        u64 args[2] = { static_cast<u64>(hwnd), lparam };
        u64 cb_ret = m_guest_call(enum_proc, args, 2, is_64bit);
        if (cb_ret == 0) {
            // Stop enumeration when callback returns FALSE. Learn: the
            // callback sets the last error it wants the caller to see; it
            // passes through untouched (measured on Windows 11:
            // last_error_on_success_user_probe.expected).
            m.set_return(0);
            return;
        }
    }

    m.set_return(1);
}

void User32ExtManager::impl_EnumThreadWindows(Marshaler& m) {
    // BOOL WINAPI EnumThreadWindows(
    //     DWORD dwThreadId, WNDENUMPROC lpfn, LPARAM lParam);
    const u32 thread_id = static_cast<u32>(m.arg(0));
    const GuestAddr enum_proc = m.arg_ptr(1);
    const u64 lparam = m.arg(2);

    if (enum_proc == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!m_guest_call) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    // EnumThreadWindows enumerates nonchild windows only. Snapshot the
    // process-local top-level list before entering guest callbacks so a
    // callback may safely create or destroy windows.
    // A thread of another process is enumerated the same way (measured:
    // a second process walks a game's threads with Thread32Next and finds
    // its window with EnumThreadWindows); its nonchild windows are the ones
    // it published.
    std::vector<windowing::HWND> owned;
    for (const auto hwnd : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
        const auto* window = m_hwnd_mgr.find(hwnd);
        if (window != nullptr && window->owner_thread_id == thread_id) owned.push_back(hwnd);
    }
    if (owned.empty()) {
        const u32 self_pid = static_cast<u32>(::getpid());
        for (const auto& entry : ipc::hwnd_registry_enumerate()) {
            const bool is_top = entry.parent_hwnd == 0 ||
                                entry.parent_hwnd == windowing::HWND_DESKTOP;
            if (is_top && entry.owner_host_pid != self_pid &&
                entry.owner_guest_thread_id == thread_id) {
                owned.push_back(static_cast<windowing::HWND>(entry.hwnd));
            }
        }
    }
    const bool is_64bit = m.cpu_is_64bit();
    bool found = false;
    for (const auto hwnd : owned) {
        found = true;
        const u64 args[2] = {static_cast<u64>(hwnd), lparam};
        if (m_guest_call(enum_proc, args, 2, is_64bit) == 0) {
            // The callback owns LastError when it stops enumeration.
            m.set_return(0);
            return;
        }
    }

    // Measured (s1win_msgseq2_probe enumthreadwindows_*): a thread with no
    // nonchild windows -- live, exited or unknown -- returns TRUE with
    // ERROR_INVALID_PARAMETER; Learn's "FALSE if no windows are found" does
    // not hold on Windows 11.
    if (!found) set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(1u);
}

void User32ExtManager::impl_GetWindowThreadProcessId(Marshaler& m) {
    // DWORD WINAPI GetWindowThreadProcessId(HWND hWnd, LPDWORD lpdwProcessId);
    windowing::HWND hwnd = static_cast<windowing::HWND>(m.arg(0));
    GuestAddr pid_out = m.arg_ptr(1);

    const windowing::WindowData* local = m_hwnd_mgr.find(hwnd);
    const auto foreign = local == nullptr
        ? ipc::hwnd_registry_lookup(static_cast<u32>(hwnd))
        : std::nullopt;
    if (local == nullptr && !foreign.has_value()) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0);
        return;
    }

    if (m_process_mgr == nullptr) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }

    u32 process_id = 0;
    if (local != nullptr) {
        process_id = m_process_mgr->get_current_process_id();
    } else {
        // The registry records the macOS owner. The guest reads a client ID.
        process_id = ipc::windows_process_id_for_host(foreign->owner_host_pid);
    }
    u32 thread_id = local != nullptr
        ? local->owner_thread_id
        : foreign->owner_guest_thread_id;
    if (process_id == 0 || thread_id == 0) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0);
        return;
    }
    if (pid_out != 0) {
        if (m.write_u32(pid_out, process_id).is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }
    m.set_return(thread_id);
}

void User32ExtManager::impl_IsWindowEnabled(Marshaler& m) {
    auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        // A peer process's window: its WS_DISABLED bit is not published.
        if (hwnd != 0 && ipc::hwnd_registry_is_window(static_cast<u32>(hwnd))) {
            m.set_return(1u);
            return;
        }
        // Measured (iswindowenabled_invalid): ERROR_INVALID_WINDOW_HANDLE.
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    // Only the window's own WS_DISABLED bit counts (measured,
    // iswindowenabled_child_of_disabled).
    m.set_return(win->enabled ? 1u : 0u);
}

void User32ExtManager::impl_IsChild(Marshaler& m) {
    // MS Learn: TRUE if hWnd is a child/descendant of hWndParent.
    const u32 hWndParent = static_cast<u32>(m.arg(0));
    const u32 hWnd = static_cast<u32>(m.arg(1));
    if (hWndParent == 0 || hWnd == 0 || hWndParent == hWnd) {
        m.set_return(0u);
        return;
    }
    const windowing::WindowData* child = m_hwnd_mgr.find(
        static_cast<windowing::HWND>(hWnd));
    bool is_child = false;
    for (u32 guard = 0; child && guard < 64; ++guard) {
        if (child->parent == 0 ||
            child->parent == windowing::HWND_DESKTOP) {
            break;
        }
        if (child->parent == static_cast<windowing::HWND>(hWndParent)) {
            is_child = true;
            break;
        }
        child = m_hwnd_mgr.find(child->parent);
    }
    VITREO_TRACE("[u32ext] IsChild parent=0x%x child=0x%x -> %u\n",
                 hWndParent, hWnd, is_child ? 1u : 0u);
    m.set_return(is_child ? 1u : 0u);
}

// BOOL IsHungAppWindow(HWND hwnd)
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-ishungappwindow
// TRUE when the window's thread has stopped answering messages. Vitreo
// dispatches guest messages on the owning guest thread, and a guest that has
// stopped pumping stops the whole process, so a live window is never hung.
void User32ExtManager::impl_IsHungAppWindow(Marshaler& m) {
    const auto hwnd = static_cast<u32>(m.arg(0));
    const windowing::WindowData* win =
        m_hwnd_mgr.find(static_cast<windowing::HWND>(hwnd));
    if (!win) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    m.set_return(0u);
}

void User32ExtManager::impl_EnumChildWindows(Marshaler& m) {
    // BOOL EnumChildWindows(HWND hWndParent, WNDENUMPROC lpEnumFunc, LPARAM)
    //
    // Learn: enumerates the child windows of hWndParent, including their
    // descendants, stopping when the callback returns FALSE; a NULL parent is
    // EnumWindows. Measured (s1win_api_probe enumchildwindows_*): the order
    // is depth-first pre-order in Z order; the return value is TRUE only when
    // at least one child was enumerated and none stopped it; an invalid
    // parent is ERROR_INVALID_WINDOW_HANDLE.
    const auto parent = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr enum_proc = m.arg_ptr(1);
    const u64 lparam = m.arg(2);
    if (parent == windowing::NULL_HWND) {
        impl_EnumWindows_values(m, enum_proc, lparam);
        return;
    }
    const bool local = m_hwnd_mgr.is_valid(parent);
    if (!local && !ipc::hwnd_registry_is_window(static_cast<u32>(parent))) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (!m_guest_call || enum_proc == 0) {
        m.set_return(0u);
        return;
    }

    // Snapshot the whole list first (Windows builds it before calling back):
    // the callback may create or destroy windows.
    std::vector<ipc::HwndRegistryEntry> peers;
    const u32 self_pid = static_cast<u32>(::getpid());
    for (const auto& entry : ipc::hwnd_registry_enumerate()) {
        if (entry.owner_host_pid != self_pid) peers.push_back(entry);
    }
    std::vector<windowing::HWND> order;
    auto collect = [&](auto&& self, windowing::HWND p) -> void {
        for (windowing::HWND child : m_hwnd_mgr.enum_children(p)) {
            order.push_back(child);
            self(self, child);
        }
        // Children another capsule process created under this window.
        for (const auto& peer : peers) {
            if (peer.parent_hwnd == p && peer.hwnd != p) {
                order.push_back(static_cast<windowing::HWND>(peer.hwnd));
                self(self, static_cast<windowing::HWND>(peer.hwnd));
            }
        }
    };
    collect(collect, parent);

    const bool is_64bit = m.cpu_is_64bit();
    bool any = false;
    for (windowing::HWND child : order) {
        if (!m_hwnd_mgr.is_valid(child) &&
            !ipc::hwnd_registry_is_window(static_cast<u32>(child))) {
            continue;  // destroyed by an earlier callback
        }
        any = true;
        const u64 args[2] = {static_cast<u64>(child), lparam};
        if (m_guest_call(enum_proc, args, 2, is_64bit) == 0) {
            m.set_return(0u);
            return;
        }
    }
    m.set_return(any ? 1u : 0u);
}

void User32ExtManager::impl_IsWindow(Marshaler& m) {
    auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    // Windows IsWindow is process-global for HWNDs. Guest processes are
    // separate host processes, so a published HWND owned by a peer still
    // answers TRUE. Callers gate StretchDIBits present on IsWindow.
    bool valid = m_hwnd_mgr.is_valid(hwnd) ||
                 ipc::hwnd_registry_is_window(static_cast<u32>(hwnd));
    m.set_return(valid ? 1u : 0u);
}

} // namespace vitreo::winapi::user32
