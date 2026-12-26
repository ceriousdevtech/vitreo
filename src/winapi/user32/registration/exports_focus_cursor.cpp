// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_focus_cursor.cpp
/// @brief user32 extended export table, slice "focus_cursor".
///
/// Focus, cursor, window placement and message-filter stubs.
///
/// One contiguous run of the former create_user32_ext_thunks body, moved
/// verbatim; user32_ext_registration.cpp calls the slices in registration
/// order.

#include "ipc/startup_message.hpp"
#include "winapi/user32/registration/registration_parts.hpp"
#include "windowing/model/diag_flags.hpp"
#include "core/base/diag_switches.hpp"

#include "ipc/hwnd_registry.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/user32/windows/set_cursor_pos.hpp"
#include "winapi/user32/messages/mouse_in_pointer.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/user32/windows/kbd_layout.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <set>

#include <mutex>

#include <unordered_map>

namespace vitreo::winapi::inline user32 {

namespace {

// =========================================================================
// Focus, rectangle, string-resource and capture exports (the first
// run registered; Solitaire was the application that needed them)
// =========================================================================

// SetFocus sets the calling input queue's keyboard focus, sends the
// synchronous focus transition, and returns the previously focused HWND.
void user32_SetFocus(Marshaler& m, User32ExtManager& mgr) {
    // s2msg_input_probe: an invalid window fails with
    // ERROR_INVALID_WINDOW_HANDLE; a window of another (unattached)
    // thread with ERROR_ACCESS_DENIED, focus unchanged; success sets
    // the last error to 0 and returns the previous focus of the
    // caller's queue.
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const auto focus = mgr.m_focus_hwnd;
    const auto prev = mgr.window_in_caller_queue(focus) ? focus : 0;
    static const bool focus_diag_on = switches::diag::focus_diag.enabled();
    if (focus_diag_on) {
        std::fprintf(stderr, "[focus] guest SetFocus(0x%x) prev=0x%x\n",
                     hwnd, prev);
    }
    if (hwnd == windowing::NULL_HWND) {
        if (prev != windowing::NULL_HWND) {
            (void)mgr.set_keyboard_focus(prev, false);
        }
        set_last_error(0);
        m.set_return(static_cast<u32>(prev));
        return;
    }
    const windowing::WindowData* window = mgr.hwnd_mgr().find(hwnd);
    if (window == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (!mgr.window_in_caller_queue(hwnd)) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0u);
        return;
    }
    if (!window->enabled) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    (void)mgr.set_keyboard_focus(hwnd, true);
    set_last_error(0);
    m.set_return(static_cast<u32>(prev));
}

// CopyRect(LPRECT dst, const RECT* src) → copy 16 bytes
void user32_CopyRect(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    GuestAddr dst = m.arg_ptr(0);
    GuestAddr src = m.arg_ptr(1);
    if (dst != 0 && src != 0) {
        u8 buf[16];
        if (mgr.memory().read_bytes(src, buf, 16)) {
            (void)mgr.memory().write_bytes(dst, buf, 16);
        }
    }
    m.set_return(1u);
}

// LoadStringA(HINSTANCE, UINT id, LPSTR buf, int cchMax) → load resource string as ANSI
void user32_LoadStringA(Marshaler& m, User32ExtManager& mgr) {
    u32 instance = static_cast<u32>(m.arg(0));
    u32 id = static_cast<u32>(m.arg(1));
    GuestAddr buf = m.arg_ptr(2);
    u32 cch_max = static_cast<u32>(m.arg(3));
    if (buf == 0 || cch_max == 0) {
        m.set_return(0u);
        return;
    }

    // String tables are stored in blocks of 16 strings.
    u16 block_id = static_cast<u16>((id / 16u) + 1u);
    u16 index_in_block = static_cast<u16>(id % 16u);

    auto entry = windowing::find_resource(
        mgr.memory(), mgr.rsrc_image_base(), mgr.rsrc_rva(), mgr.rsrc_size(),
        windowing::RT::STRING, block_id);

    if (!entry.data || entry.size < 2) {
        (void)mgr.memory().write_u8(buf, 0);
        m.set_return(0u);
        return;
    }

    // Walk length-prefixed UTF-16LE strings to the desired index.
    const u8* p = entry.data;
    const u8* end = entry.data + entry.size;
    for (u16 i = 0; i < 16; ++i) {
        if (p + 2 > end) break;
        u16 len = static_cast<u16>(p[0] | (static_cast<u16>(p[1]) << 8));
        p += 2;
        u32 bytes = static_cast<u32>(len) * 2u;
        if (p + bytes > end) break;

        if (i == index_in_block) {
            u32 copy_len = std::min<u32>(len, cch_max - 1);
            for (u32 j = 0; j < copy_len; ++j) {
                u16 ch = static_cast<u16>(p[j * 2] | (static_cast<u16>(p[j * 2 + 1]) << 8));
                // Narrow to ANSI: keep chars <= 0xFF, replace others with '?'
                u8 ansi = (ch <= 0xFF) ? static_cast<u8>(ch) : static_cast<u8>('?');
                (void)mgr.memory().write_u8(buf + j, ansi);
            }
            (void)mgr.memory().write_u8(buf + copy_len, 0);
            VITREO_TRACE("[user32_ext] LoadStringA(id=%u) -> %u chars\n", id, copy_len);
            m.set_return(copy_len);
            return;
        }
        p += bytes;
    }

    (void)mgr.memory().write_u8(buf, 0);
    m.set_return(0u);
}

// GetCapture() → returns HWND that has mouse capture
void user32_GetCapture(Marshaler& m, User32ExtManager& mgr) {
    // Learn GetCapture: the capture window "associated with the
    // current thread"; another queue's capture reads as NULL.
    const auto capture = mgr.hwnd_mgr().get_capture();
    m.set_return(mgr.window_in_caller_queue(capture) ? capture : 0u);
}

// ShowCursor(BOOL bShow) → returns display count
void user32_ShowCursor(Marshaler& m, User32ExtManager& mgr) {
    u32 bShow = static_cast<u32>(m.arg(0));
    if (bShow) {
        mgr.m_cursor_display_count++;
    } else {
        mgr.m_cursor_display_count--;
    }
    // Win32: the cursor is displayed when the internal count is >= 0.
    // Mirror that onto the native cursor so a guest that draws its own
    // software cursor does not show a doubled macOS cursor.
    mgr.set_native_cursor_visible(
        mgr.m_current_cursor != 0 && mgr.m_cursor_display_count >= 0);
    if (windowing::diag::input_diag()) {
        std::fprintf(stderr, "[input] ShowCursor show=%u count=%d\n",
                     bShow != 0 ? 1u : 0u,
                     mgr.m_cursor_display_count);
    }
    m.set_return(static_cast<u32>(mgr.m_cursor_display_count));
}

// IsIconic(HWND hWnd) → BOOL
void user32_IsIconic(Marshaler& m, User32ExtManager& mgr) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const windowing::WindowData* win = mgr.hwnd_mgr().find(hwnd);
    // Measured (isiconic_invalid): ERROR_INVALID_WINDOW_HANDLE.
    if (!win && !mgr.window_exists(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    // Another process's window answers from the state its owner published.
    const auto peer = win ? std::nullopt : ipc::hwnd_registry_attributes(static_cast<u32>(hwnd));
    const bool iconic = win ? win->minimized : peer && peer->minimized;
    VITREO_TRACE(
        "[user32_ext] IsIconic(hwnd=0x%x) -> %u\n",
        hwnd, iconic ? 1u : 0u);
    m.set_return(iconic ? 1u : 0u);
}

// AdjustWindowRect(LPRECT lpRect, DWORD dwStyle, BOOL bMenu)
void user32_AdjustWindowRect(Marshaler& m, User32ExtManager& mgr) {
    // BOOL AdjustWindowRect(LPRECT, DWORD dwStyle, BOOL bMenu)
    // Identical to AdjustWindowRectEx with dwExStyle == 0.
    const GuestAddr rp = m.arg_ptr(0);
    const auto style = static_cast<u32>(m.arg(1));
    const bool has_menu = m.arg(2) != 0;
    if (rp == 0) { m.set_return(0u); return; }
    const bool ok =
        adjust_window_rect(mgr.memory(), rp, style, has_menu, 0);
    m.set_return(ok ? 1u : 0u);
}

// BOOL ChangeWindowMessageFilterEx(HWND, UINT message, DWORD action,
//                                   PCHANGEFILTERSTRUCT)
//
// UIPI message filtering. Vitreo runs every guest process at a single
// integrity level, so no message is ever blocked by UIPI and the call
// succeeds; the contract that matters is the arity, the parameter
// validation and the CHANGEFILTERSTRUCT out-parameter.
void user32_ChangeWindowMessageFilterEx(Marshaler& m, User32ExtManager& mgr) {
    constexpr u32 MSGFLT_RESET = 0, MSGFLT_ALLOW = 1,
                  MSGFLT_DISALLOW = 2;
    constexpr u32 MSGFLT_STATUS_ERROR = 0,
                  MSGFLT_STATUS_ALWAYS_ALLOW = 1,
                  MSGFLT_STATUS_ALWAYS_DISALLOW = 2;

    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const auto message = static_cast<u32>(m.arg(1));
    const auto action = static_cast<u32>(m.arg(2));
    const GuestAddr cfs = m.arg_ptr(3);

    if (hwnd == 0 || !mgr.hwnd_mgr().find(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (action != MSGFLT_RESET && action != MSGFLT_ALLOW &&
        action != MSGFLT_DISALLOW) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    if (cfs != 0) {
        // cbSize must be sizeof(CHANGEFILTERSTRUCT) == 8.
        const u32 cb_size = mgr.memory().read_u32(cfs).value_or(0);
        if (cb_size != 8) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        const u32 ext_status =
            action == MSGFLT_ALLOW    ? MSGFLT_STATUS_ALWAYS_ALLOW
            : action == MSGFLT_DISALLOW ? MSGFLT_STATUS_ALWAYS_DISALLOW
                                        : MSGFLT_STATUS_ERROR;
        (void)mgr.memory().write_u32(cfs + 4, ext_status);
    }
    VITREO_TRACE(
        "[user32_ext] ChangeWindowMessageFilterEx(hwnd=0x%x, msg=0x%x,"
        " action=%u) -> 1\n",
        hwnd, message, action);
    m.set_return(1u);
}

// BOOL ChangeWindowMessageFilter(UINT message, DWORD dwFlag)
//
// The process-wide predecessor of the Ex form; same UIPI reasoning.
void user32_ChangeWindowMessageFilter(Marshaler& m) {
    constexpr u32 MSGFLT_ADD = 1, MSGFLT_REMOVE = 2;
    const auto flag = static_cast<u32>(m.arg(1));
    if (flag != MSGFLT_ADD && flag != MSGFLT_REMOVE) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

// SetCursorPos(int X, int Y) → BOOL. SetPhysicalCursorPos takes the same
// point: no process is DPI-scaled, so physical equals logical.
void user32_SetCursorPos(Marshaler& m, User32ExtManager& mgr) {
    impl_SetCursorPos(m, mgr.cursor_host(), mgr.guest_virtual_screen_rect());
}

// ClientToScreen(HWND hWnd, LPPOINT lpPoint) → BOOL
void user32_ClientToScreen(Marshaler& m, User32ExtManager& mgr) {
    auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    GuestAddr pp = m.arg_ptr(1);
    // Measured (clienttoscreen_invalid): ERROR_INVALID_WINDOW_HANDLE.
    if (hwnd != windowing::HWND_DESKTOP && !mgr.window_exists(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (pp == 0) { m.set_return(0u); return; }

    // Read client POINT
    i32 px = static_cast<i32>(mgr.memory().read_u32(pp).value_or(0));
    i32 py = static_cast<i32>(mgr.memory().read_u32(pp + 4).value_or(0));

    // Convert client → screen using the client-area desktop origin
    // (outer origin + NC insets), not GetWindowRect's outer corner.
    auto origin = mgr.is_virtual_fullscreen_window(hwnd)
        ? windowing::Point{0, 0}
        : client_origin_to_desktop(mgr.hwnd_mgr(), hwnd);
    px += origin.x;
    py += origin.y;

    (void)mgr.memory().write_u32(pp,     static_cast<u32>(px));
    (void)mgr.memory().write_u32(pp + 4, static_cast<u32>(py));
    m.set_return(1u);
}

// GetKeyState(int nVirtKey) → SHORT -- query the calling thread's
// input-state table, which SetKeyboardState and message removal update.
void user32_GetKeyState(Marshaler& m, User32ExtManager& mgr) {
    u32 vk = static_cast<u32>(m.arg(0));
    i16 state = mgr.thread_key_state(vk);
    if (windowing::diag::input_diag()) {
        std::fprintf(stderr, "[input] GetKeyState vk=0x%02x -> 0x%04x\n",
                     vk, static_cast<u16>(state));
    }
    m.set_return(static_cast<u64>(static_cast<u16>(state)));
}

// CheckRadioButton(HWND hDlg, int first, int last, int check) → BOOL
void user32_CheckRadioButton(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    auto hDlg  = static_cast<windowing::HWND>(m.arg(0));
    auto first = static_cast<u32>(m.arg(1));
    auto last  = static_cast<u32>(m.arg(2));
    auto check = static_cast<u32>(m.arg(3));

    VITREO_TRACE( "[user32_ext] CheckRadioButton(dlg=0x%x, first=%u, last=%u, check=%u)\n",
                 hDlg, first, last, check);

    auto children = mgr.hwnd_mgr().enum_children(hDlg);
    for (auto ch : children) {
        const auto* wd = mgr.hwnd_mgr().find(ch);
        if (!wd) continue;
        u32 id = wd->ctrl_id;
        if (id >= first && id <= last) {
            bool should_check = (id == check);
            mgr.control_host().set_button_check(ch, should_check);
        }
    }
    m.set_return(1u);
}

/// WINDOWPLACEMENT's coordinate rule (Learn, WINDOWPLACEMENT Remarks): for
/// a top-level window without WS_EX_TOOLWINDOW, rcNormalPosition is in
/// WORKSPACE coordinates -- offset by the application toolbars (on a Mac,
/// the menu bar) that the work area leaves out; otherwise it is in screen
/// coordinates. The offset is the work area's inset from its monitor's
/// origin, taken from the monitor nearest the rectangle: the same transform
/// a program applies to GetWindowRect to compare the two (rcMonitor - rcWork
/// of MonitorFromWindow's monitor).
bool placement_uses_workspace(u32 style, u32 ex_style) {
    constexpr u32 WS_CHILD = 0x40000000u;
    constexpr u32 WS_EX_TOOLWINDOW = 0x00000080u;
    return (style & WS_CHILD) == 0 && (ex_style & WS_EX_TOOLWINDOW) == 0;
}

windowing::Point workspace_inset(const User32ExtManager& mgr, const windowing::Rect& screen) {
    constexpr u32 kMonitorDefaultToNearest = 2;
    const int index =
        mgr.monitor_index(mgr.monitor_from_rect_rule(screen, kMonitorDefaultToNearest, false));
    const auto monitors = mgr.guest_monitors();
    if (index < 0 || static_cast<usize>(index) >= monitors.size()) return {0, 0};
    const auto& mon = monitors[static_cast<usize>(index)];
    return {mon.work_left - mon.left, mon.work_top - mon.top};
}

windowing::Rect screen_to_workspace(const User32ExtManager& mgr, windowing::Rect r) {
    const windowing::Point inset = workspace_inset(mgr, r);
    return {r.left - inset.x, r.top - inset.y, r.right - inset.x, r.bottom - inset.y};
}

// GetWindowPlacement(HWND hWnd, WINDOWPLACEMENT* lpwndpl) → BOOL
void user32_GetWindowPlacement(Marshaler& m, User32ExtManager& mgr) {
    constexpr u32 kWindowPlacementSize = 44;
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr placement = m.arg_ptr(1);
    const windowing::WindowData* win = mgr.hwnd_mgr().find(hwnd);
    // Another process's window answers from the state its owner published
    // (cross_process_find_window_probe "GetWindowPlacement").
    const auto attrs = win ? std::nullopt
                           : ipc::hwnd_registry_attributes(static_cast<u32>(hwnd));
    if (!win && !attrs) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (placement == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    if (!win) {
        if (m.read_u32(placement).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
        (void)m.write_u32(placement, kWindowPlacementSize);
        const u32 remote_show = attrs->minimized
            ? static_cast<u32>(windowing::SW::SHOWMINIMIZED)
            : attrs->maximized ? static_cast<u32>(windowing::SW::SHOWMAXIMIZED)
                               : static_cast<u32>(windowing::SW::SHOWNORMAL);
        windowing::Rect remote_normal{attrs->normal_left, attrs->normal_top,
                                      attrs->normal_right, attrs->normal_bottom};
        if (placement_uses_workspace(attrs->style, attrs->ex_style)) {
            remote_normal = screen_to_workspace(mgr, remote_normal);
        }
        const std::array<u32, 10> remote_values{
            0u, remote_show, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
            static_cast<u32>(remote_normal.left), static_cast<u32>(remote_normal.top),
            static_cast<u32>(remote_normal.right), static_cast<u32>(remote_normal.bottom)};
        for (usize i = 0; i < remote_values.size(); ++i) {
            if (m.write_u32(placement + 4 + i * 4, remote_values[i]).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0u);
                return;
            }
        }
        m.set_return(1u);
        return;
    }
    const auto length = m.read_u32(placement);
    if (length.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    // GetWindowPlacement does not check the caller's length; it
    // writes sizeof(WINDOWPLACEMENT) back (measured,
    // getwindowplacement_length0: TRUE, length 44).
    (void)length;
    (void)m.write_u32(placement, kWindowPlacementSize);

    const u32 show_cmd = win->minimized
        ? static_cast<u32>(windowing::SW::SHOWMINIMIZED)
        : win->maximized
            ? static_cast<u32>(windowing::SW::SHOWMAXIMIZED)
            : static_cast<u32>(windowing::SW::SHOWNORMAL);
    // The restored rectangle of a window that is neither minimized nor
    // maximized is where it is now (the rule window_publication.cpp
    // publishes for other processes): MoveWindow / SetWindowPos and native
    // drags move it, and normal_rect is only parked on a min/max transition.
    constexpr u32 kWsChild = 0x40000000u;
    windowing::Rect normal = win->normal_rect;
    if ((win->style & kWsChild) == 0 && !win->minimized && !win->maximized) {
        normal = win->rect;
    }
    if (placement_uses_workspace(win->style, win->ex_style)) {
        normal = screen_to_workspace(mgr, normal);
    }
    const std::array<u32, 10> values{
        0u,
        show_cmd,
        static_cast<u32>(win->minimized_position.x),
        static_cast<u32>(win->minimized_position.y),
        static_cast<u32>(win->maximized_position.x),
        static_cast<u32>(win->maximized_position.y),
        static_cast<u32>(normal.left),
        static_cast<u32>(normal.top),
        static_cast<u32>(normal.right),
        static_cast<u32>(normal.bottom)};
    for (usize i = 0; i < values.size(); ++i) {
        if (m.write_u32(placement + 4 + i * 4, values[i]).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
    }
    m.set_return(1u);
}

// BOOL GetGUIThreadInfo(DWORD idThread, PGUITHREADINFO pgui)
//
// GUITHREADINFO: cbSize, flags, hwndActive, hwndFocus, hwndCapture,
// hwndMenuOwner, hwndMoveSize, hwndCaret, rcCaret (72 bytes on x64, 48 on
// x86). Measured (cross_process_find_window_probe, x64 = x86): a NULL
// pointer is ERROR_NOACCESS; a wrong cbSize or a thread ID that names no
// thread is ERROR_INVALID_PARAMETER; a thread with no windows succeeds with
// every field zero; a thread whose window is active reports it as hwndActive
// and has a focus window, with flags 0 and the rest NULL -- including when
// the thread belongs to another process. idThread 0 is the foreground thread.
void user32_GetGUIThreadInfo(Marshaler& m, User32ExtManager& mgr) {
    u32 thread_id = static_cast<u32>(m.arg(0));
    const GuestAddr info = m.arg_ptr(1);
    const bool wide = m.cpu_is_64bit();
    const u32 size = wide ? 72u : 48u;
    const u32 handle = wide ? 8u : 4u;
    if (info == 0) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    const auto cb = m.read_u32(info);
    if (cb.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    if (cb.value() != size) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    const auto foreground = ipc::hwnd_registry_foreground();
    const auto foreground_entry =
        foreground ? ipc::hwnd_registry_lookup(*foreground) : std::nullopt;
    if (thread_id == 0) {
        // The foreground thread; with no foreground window there is none
        // (FALSE, last error untouched: probe "GetGUIThreadInfo(0)" from a
        // session with no foreground window).
        if (!foreground_entry) {
            m.set_return(0u);
            return;
        }
        thread_id = foreground_entry->owner_guest_thread_id;
    }

    u64 active = 0, focus = 0, capture = 0;
    const bool local_thread = thread_id == ThreadManager::get_current_thread_id_static() ||
                              mgr.thread_is_alive(thread_id);
    bool known = local_thread;
    const auto owned_by = [&](windowing::HWND hwnd) {
        const windowing::WindowData* win = mgr.hwnd_mgr().find(hwnd);
        return win != nullptr && win->owner_thread_id == thread_id;
    };
    if (local_thread) {
        if (owned_by(mgr.active_window())) active = mgr.active_window();
        if (owned_by(mgr.keyboard_focus_window())) focus = mgr.keyboard_focus_window();
        const auto held = mgr.hwnd_mgr().get_capture();
        if (owned_by(held)) capture = held;
    } else {
        // A thread of another process is known through the windows it
        // published. Its active window is the capsule's foreground window
        // when that is one of its own; the focus is reported at top-level
        // granularity because a peer's focused child is not published.
        for (const auto& entry : ipc::hwnd_registry_enumerate()) {
            if (entry.owner_guest_thread_id == thread_id) {
                known = true;
                break;
            }
        }
        if (known && foreground_entry &&
            foreground_entry->owner_guest_thread_id == thread_id) {
            active = *foreground;
            focus = *foreground;
        }
    }
    if (!known) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    (void)m.write_u32(info + 4, 0);  // flags
    GuestAddr at = info + 8;
    for (const u64 value : {active, focus, capture, u64{0}, u64{0}, u64{0}}) {
        if (wide) (void)m.write_u64(at, value);
        else (void)m.write_u32(at, static_cast<u32>(value));
        at += handle;
    }
    for (u32 i = 0; i < 4; ++i) (void)m.write_u32(at + i * 4, 0);  // rcCaret
    m.set_return(1u);
}

// IsZoomed(HWND hWnd) → BOOL
void user32_IsZoomed(Marshaler& m, User32ExtManager& mgr) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const windowing::WindowData* win = mgr.hwnd_mgr().find(hwnd);
    // Measured (iszoomed_invalid): ERROR_INVALID_WINDOW_HANDLE.
    if (!win && !mgr.window_exists(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    const auto peer = win ? std::nullopt : ipc::hwnd_registry_attributes(static_cast<u32>(hwnd));
    const bool zoomed = win ? win->maximized : peer && peer->maximized;
    VITREO_TRACE(
        "[user32_ext] IsZoomed(hwnd=0x%x) -> %u\n",
        hwnd, zoomed ? 1u : 0u);
    m.set_return(zoomed ? 1u : 0u);
}

// IsWindowArranged(HWND) -- Windows 10 1903+. Arranged means snapped and is
// distinct from normal, minimized, and maximized. Vitreo currently has no
// snap-window state, so every valid or invalid HWND is not arranged.
void user32_IsWindowArranged(Marshaler& m) { m.set_return(0u); }

// WaitMessage() → BOOL
void user32_WaitMessage(Marshaler& m, User32ExtManager& mgr) {
    ipc::notify_startup_message();
    bool ready = mgr.wait_message();
    VITREO_TRACE("[user32_ext] WaitMessage() → %u\n", ready ? 1u : 0u);
    m.set_return(ready ? 1u : 0u);
}

// UnionRect(LPRECT lprcDst, const RECT* lprcSrc1, const RECT* lprcSrc2) → BOOL
// Learn: the smallest rectangle containing both; empty rectangles are
// ignored. Measured (s1win_api_probe union*): one empty source yields
// the other; two empty sources yield FALSE and an empty destination; a
// NULL argument yields FALSE with the destination untouched.
void user32_UnionRect(Marshaler& m, User32ExtManager& mgr) {
    const GuestAddr dst = m.arg_ptr(0);
    const GuestAddr src1 = m.arg_ptr(1);
    const GuestAddr src2 = m.arg_ptr(2);
    if (dst == 0 || src1 == 0 || src2 == 0) { m.set_return(0u); return; }
    auto read = [&](GuestAddr p, i32 (&r)[4]) {
        for (u32 i = 0; i < 4; ++i) {
            r[i] = static_cast<i32>(mgr.memory().read_u32(p + i * 4).value_or(0));
        }
    };
    i32 a[4], b[4], out[4] = {0, 0, 0, 0};
    read(src1, a);
    read(src2, b);
    const bool a_empty = a[0] >= a[2] || a[1] >= a[3];
    const bool b_empty = b[0] >= b[2] || b[1] >= b[3];
    bool ok = true;
    if (a_empty && b_empty) {
        ok = false;
    } else if (a_empty) {
        for (u32 i = 0; i < 4; ++i) out[i] = b[i];
    } else if (b_empty) {
        for (u32 i = 0; i < 4; ++i) out[i] = a[i];
    } else {
        out[0] = std::min(a[0], b[0]);
        out[1] = std::min(a[1], b[1]);
        out[2] = std::max(a[2], b[2]);
        out[3] = std::max(a[3], b[3]);
    }
    for (u32 i = 0; i < 4; ++i) {
        (void)mgr.memory().write_u32(dst + i * 4, static_cast<u32>(out[i]));
    }
    m.set_return(ok ? 1u : 0u);
}

constexpr ExportRow<User32ExtManager> kFocusCursorExports[] = {
    row<User32ExtManager, user32_SetFocus>("SetFocus", 0, 4),
    row<User32ExtManager, user32_CopyRect>("CopyRect", 0, 8),
    row<User32ExtManager, user32_LoadStringA>("LoadStringA", 0, 16),
    row<User32ExtManager, user32_GetCapture>("GetCapture", 0, 0),
    // GetMenu(HWND hWnd) → returns HMENU
    row<User32ExtManager, &User32ExtManager::impl_GetMenu>("GetMenu", 0, 4),
    row<User32ExtManager, user32_ShowCursor>("ShowCursor", 0, 4),
    row<User32ExtManager, user32_IsIconic>("IsIconic", 0, 4),
    row<User32ExtManager, user32_AdjustWindowRect>("AdjustWindowRect", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_RegisterWindowMessageW>("RegisterWindowMessageW", 0, 4),
    row<User32ExtManager, user32_ChangeWindowMessageFilterEx>("ChangeWindowMessageFilterEx", 0, 16),
    row<User32ExtManager, user32_ChangeWindowMessageFilter>("ChangeWindowMessageFilter", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_RegisterShellHookWindow>("RegisterShellHookWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_DeregisterShellHookWindow>("DeregisterShellHookWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetLastInputInfo>("GetLastInputInfo", 0, 4),
    // InvertRect(HDC hDC, const RECT* lprc) → BOOL (stub: TRUE)
    row<User32ExtManager, &User32ExtManager::impl_InvertRect>("InvertRect", 0, 8),
    row<User32ExtManager, user32_SetCursorPos>("SetCursorPos", 0, 8),
    row<User32ExtManager, user32_SetCursorPos>("SetPhysicalCursorPos", 0, 8),
    row<User32ExtManager, user32_ClientToScreen>("ClientToScreen", 0, 8),
    row<User32ExtManager, user32_GetKeyState>("GetKeyState", 0, 4),
    row<User32ExtManager, user32_CheckRadioButton>("CheckRadioButton", 0, 16),
    row<User32ExtManager, user32_GetWindowPlacement>("GetWindowPlacement", 0, 8),
    row<User32ExtManager, user32_GetGUIThreadInfo>("GetGUIThreadInfo", 0, 8),
    row<User32ExtManager, user32_IsZoomed>("IsZoomed", 0, 4),
    row<User32ExtManager, user32_IsWindowArranged>("IsWindowArranged", 0, 4),
    // DrawMenuBar(HWND hWnd) → BOOL
    row<User32ExtManager, &User32ExtManager::impl_DrawMenuBar>("DrawMenuBar", 0, 4),
    // GetSubMenu(HMENU hMenu, int nPos) → HMENU
    row<User32ExtManager, &User32ExtManager::impl_GetSubMenu>("GetSubMenu", 0, 8),
    row<User32ExtManager, user32_WaitMessage>("WaitMessage", 0, 0),
    row<User32ExtManager, user32_UnionRect>("UnionRect", 0, 12),
};

}  // namespace

void add_user32_ext_exports_focus_cursor(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kFocusCursorExports, mgr);
}

} // namespace vitreo::winapi::user32
