// SPDX-License-Identifier: LGPL-2.1-only

/// @file window_tasks.cpp
/// @brief EndTask, LockWorkStation, GetWindowModuleFileName(A/W),
///        IsGUIThread, AnimateWindow, EndMenu and HiliteMenuItem.
///
/// Contract: the Microsoft Learn page of each function (winuser.h); AW_*,
/// MF_* constants from the 10.0.26100.0 WinUser.h. What Learn leaves open
/// was measured on Windows 11 by tools/oracle_probe/wine_staples_batch2_probe.c
/// ("-- EndTask", "-- GetWindowModuleFileNameW", "-- IsGUIThread",
/// "-- AnimateWindow", "-- EndMenu", "-- HiliteMenuItem"; .expected, x86 =
/// x64 unless noted). The rules are on each function.

#include "winapi/user32/registration/registration_parts.hpp"
#include "winapi/user32/windows/gui_thread.hpp"
#include "winapi/user32/messages/message_send.hpp"

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "windowing/model/hwnd_manager.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <unistd.h>

namespace vitreo::winapi::inline user32 {

namespace {

constexpr u32 WM_CLOSE = 0x0010;
constexpr u32 ERROR_MOD_NOT_FOUND = 126;

std::mutex g_gui_mutex;
std::set<u32> g_gui_threads;

}  // namespace

void mark_gui_thread(u32 thread_id) {
    std::lock_guard lock(g_gui_mutex);
    g_gui_threads.insert(thread_id);
}

bool gui_thread_marked(u32 thread_id) {
    std::lock_guard lock(g_gui_mutex);
    return g_gui_threads.contains(thread_id);
}

// BOOL IsGUIThread(BOOL bConvert). A thread becomes a GUI thread on its first
// window-manager call (Learn "About Messages and Message Queues": the system
// creates a thread's queue when it first calls a USER or GDI function).
// Measured: a new thread is FALSE; bConvert (any nonzero value) converts it
// and returns TRUE; PeekMessage and GetDC convert it; the last error is
// untouched. Here the conversions recorded are bConvert, GetMessage /
// PeekMessage and owning a window; a thread that has only called GDI is not
// counted.
void User32ExtManager::impl_IsGUIThread(Marshaler& m) {
    const u32 tid = ThreadManager::get_current_thread_id_static();
    if (gui_thread_marked(tid) || m_hwnd_mgr.thread_has_windows(tid)) {
        m.set_return(1u);
        return;
    }
    if (m.arg32(0) != 0) {
        mark_gui_thread(tid);
        m.set_return(1u);
        return;
    }
    m.set_return(0u);
}

// BOOL EndTask(HWND hWnd, BOOL fShutDown, BOOL fForce) (Learn: fShutDown is
// ignored; WM_CLOSE first, and with fForce the window is destroyed if that
// does not close it). Measured with a window of another process:
//  * NULL or an unknown window: FALSE / ERROR_INVALID_HANDLE;
//  * a window that closes on WM_CLOSE: TRUE, returning at once;
//  * one that ignores WM_CLOSE: without fForce TRUE after a wait of several
//    seconds with the window left alive; with fForce TRUE within a second,
//    the owning process terminated with exit code 0;
//  * a window of the calling thread blocks Windows (EndTask waits on its own
//    queue); Vitreo posts the WM_CLOSE and returns TRUE instead of
//    deadlocking, and never terminates the calling process.
void User32ExtManager::impl_EndTask(Marshaler& m) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    (void)m.arg32(1);  // fShutDown: ignored
    const bool force = m.arg32(2) != 0;
    constexpr auto kGentleWait = std::chrono::milliseconds(5000);  // HungAppTimeout default
    constexpr auto kForceWait = std::chrono::milliseconds(500);
    const auto wait_closed = [](auto alive, std::chrono::milliseconds limit) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (alive() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return !alive();
    };
    if (hwnd != windowing::NULL_HWND && m_hwnd_mgr.find(hwnd) != nullptr) {
        const auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
        if (m_msgsend_mgr == nullptr || !m_msgsend_mgr->post_message(hwnd, WM_CLOSE, 0, 0)) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0u);
            return;
        }
        const bool own_thread = owner && *owner == ThreadManager::get_current_thread_id_static();
        if (!own_thread) {
            (void)wait_closed([&] { return m_hwnd_mgr.find(hwnd) != nullptr; },
                              force ? kForceWait : kGentleWait);
        }
        if (force && m_hwnd_mgr.find(hwnd) != nullptr) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!EndTask: forcing a window of the "
                                     "calling process closed (that would terminate the caller)\n");
            }
        }
        m.set_return(1u);
        return;
    }
    const auto remote = hwnd != windowing::NULL_HWND ? ipc::hwnd_registry_lookup(static_cast<u32>(hwnd))
                                                     : std::nullopt;
    if (!remote || remote->owner_host_pid == static_cast<u32>(::getpid())) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    const auto pid = static_cast<pid_t>(remote->owner_host_pid);
    const windowing::Point cursor{};
    const ipc::PostedMessagePoint peer_cursor{cursor.x, cursor.y};
    if (!ipc::remote_post_message(pid, static_cast<u32>(hwnd), WM_CLOSE, 0, 0, peer_cursor)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    const bool closed = wait_closed(
        [&] { return ipc::hwnd_registry_lookup(static_cast<u32>(hwnd)).has_value(); },
        force ? kForceWait : kGentleWait);
    if (!closed && force) {
        if (ipc::ProcessObject* process = ipc::track_process(pid)) {
            (void)ipc::terminate_process(*process, 0);
        }
    }
    m.set_return(1u);
}

// BOOL LockWorkStation(void). Locking the Mac's login session from a guest
// is not something Vitreo does (owner decision): the call fails where it is
// made, FALSE / ERROR_NOT_SUPPORTED, with a one-time UNIMPLEMENTED line
// (Learn: zero on failure; the request is never initiated).
void User32ExtManager::impl_LockWorkStation(Marshaler& m) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!reported.test_and_set()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!LockWorkStation: Vitreo does not lock "
                             "the host login session\n");
    }
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0u);
}

// UINT GetWindowModuleFileName(HWND, LPTSTR pszFileName, UINT cchFileNameMax)
// Measured: the path of the module whose handle is the window's
// GWLP_HINSTANCE (the EXE for NULL); a window of another thread of this
// process works; the desktop window and other processes' windows are 0 /
// ERROR_MOD_NOT_FOUND, with an empty string stored on x64 (x86 leaves the
// buffer); NULL or an unknown window 0 / ERROR_INVALID_WINDOW_HANDLE with the
// buffer untouched. A buffer that holds the path and its terminator gets it
// and the length returns, the last error set to 0; a shorter one gets
// cch - 1 characters and a terminator and the call returns cch with
// ERROR_INSUFFICIENT_BUFFER; cch 0 is 0 / ERROR_INSUFFICIENT_BUFFER with
// nothing written. A NULL buffer faults (access violation), as on Windows.
void User32ExtManager::impl_GetWindowModuleFileName(Marshaler& m, bool wide) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    const windowing::WindowData* win = hwnd != windowing::NULL_HWND ? m_hwnd_mgr.find(hwnd) : nullptr;
    const bool desktop = hwnd == windowing::HWND_DESKTOP;
    const bool remote = win == nullptr && !desktop && hwnd != windowing::NULL_HWND &&
                        ipc::hwnd_registry_lookup(static_cast<u32>(hwnd)).has_value();
    if (win == nullptr && !desktop && !remote) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    const std::string* path = nullptr;
    if (win != nullptr && m_module_mgr != nullptr) {
        path = m_module_mgr->module_path(static_cast<GuestAddr>(win->hinstance));
        if (path == nullptr && win->hinstance == 0) path = m_module_mgr->module_path(0);
    }
    if (path == nullptr) {
        if (buffer != 0 && cch != 0 && m.cpu_is_64bit()) {
            (void)(wide ? m.write_u16(buffer, 0) : m.write_u8(buffer, 0));
        }
        set_last_error(ERROR_MOD_NOT_FOUND);
        m.set_return(0u);
        return;
    }
    std::vector<u16> units;
    if (wide) {
        units = utf8_to_utf16(*path);
    } else {
        const std::vector<u16> w = utf8_to_utf16(*path);
        std::vector<u8> bytes(w.size() * 2 + 1);
        const auto r = codepage::wide_to_multi_byte(codepage::ansi_code_page(), 0, w.data(), w.size(),
                                                    bytes.data(), bytes.size(), nullptr, false);
        units.assign(bytes.begin(), bytes.begin() + (r.ok() ? r.count : 0));
    }
    if (cch == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0u);
        return;
    }
    if (buffer == 0) {
        (void)m.raise_access_violation(true, 0);
        m.set_return(0u);
        return;
    }
    const bool fits = units.size() + 1 <= cch;
    const usize copy = fits ? units.size() : cch - 1;
    for (usize i = 0; i <= copy; ++i) {
        const u16 c = i < copy ? units[i] : 0;
        if (wide ? m.write_u16(buffer + i * 2, c).is_err() : m.write_u8(buffer + i, static_cast<u8>(c)).is_err()) {
            (void)m.raise_access_violation(true, buffer + i * (wide ? 2 : 1));
            m.set_return(0u);
            return;
        }
    }
    set_last_error(fits ? 0u : error_codes::ERROR_INSUFFICIENT_BUFFER);
    m.set_return(static_cast<u32>(fits ? units.size() : cch));
}

// BOOL AnimateWindow(HWND hWnd, DWORD dwTime, DWORD dwFlags)
// Learn: shows or hides the window with a roll, slide, collapse/expand
// (AW_CENTER) or fade (AW_BLEND, top-level windows only); fails when the
// window already has the requested visibility, when a roll or slide names
// no direction, and for AW_BLEND on a child window. Measured:
//  * NULL or an unknown window: FALSE / ERROR_INVALID_WINDOW_HANDLE; a
//    window of another thread of the process animates (Windows 11 does not
//    enforce "the calling thread must own this window");
//  * every other refusal (the cases above, a flag outside the AW_* set, a
//    child whose parent is hidden) is FALSE with the last error untouched;
//  * a window that is already WS_EX_LAYERED is shown or hidden without an
//    effect and the call is FALSE;
//  * success shows (activating only with AW_ACTIVATE) or hides the window,
//    takes about dwTime, and sets the last error to 0; AW_ACTIVATE with
//    AW_HIDE is accepted and does not activate.
// The effect itself runs on the window's NSWindow (CocoaBridge,
// cocoa_window_animation.mm). A child window has no NSWindow of its own: its
// visibility changes and the call lasts dwTime, but no effect is drawn (a
// one-time UNIMPLEMENTED line).
void User32ExtManager::impl_AnimateWindow(Marshaler& m) {
    constexpr u32 AW_HOR_POSITIVE = 0x1, AW_HOR_NEGATIVE = 0x2, AW_VER_POSITIVE = 0x4,
                  AW_VER_NEGATIVE = 0x8, AW_CENTER = 0x10, AW_HIDE = 0x10000,
                  AW_ACTIVATE = 0x20000, AW_SLIDE = 0x40000, AW_BLEND = 0x80000;
    constexpr u32 kKnown = AW_HOR_POSITIVE | AW_HOR_NEGATIVE | AW_VER_POSITIVE | AW_VER_NEGATIVE |
                           AW_CENTER | AW_HIDE | AW_ACTIVATE | AW_SLIDE | AW_BLEND;
    constexpr u32 kDirections = AW_HOR_POSITIVE | AW_HOR_NEGATIVE | AW_VER_POSITIVE | AW_VER_NEGATIVE;
    constexpr u32 WS_EX_LAYERED = 0x00080000;
    constexpr int SW_HIDE = 0, SW_SHOW = 5, SW_SHOWNA = 8;
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const u32 time = m.arg32(1);
    const u32 flags = m.arg32(2);
    const windowing::WindowData* win = hwnd != windowing::NULL_HWND ? m_hwnd_mgr.find(hwnd) : nullptr;
    if (win == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    const bool hide = (flags & AW_HIDE) != 0;
    const bool child = (win->style & windowing::WS::CHILD) != 0;
    const bool layered = (win->ex_style & WS_EX_LAYERED) != 0;
    const bool visible = (win->style & windowing::WS::VISIBLE) != 0;
    if ((flags & ~kKnown) != 0 || visible == !hide ||
        ((flags & (AW_BLEND | AW_CENTER)) == 0 && (flags & kDirections) == 0) ||
        (child && (flags & AW_BLEND) != 0) ||
        (child && win->parent != windowing::NULL_HWND && !effectively_visible(win->parent))) {
        m.set_return(0u);
        return;
    }
    if (layered && (flags & AW_BLEND) != 0) {
        (void)show_window_cmd(hwnd, hide ? SW_HIDE : SW_SHOWNA);
        m.set_return(0u);
        return;
    }
    const bool native = !child && m_host.has_native_window(hwnd);
    if (!native) {
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set()) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!AnimateWindow: the effect on a window "
                                 "without its own native window (child); visibility changes only\n");
        }
    }
    if (hide) {
        if (!native || !m_host.run_window_animation(hwnd, time, flags)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(time));
        }
        (void)show_window_cmd(hwnd, SW_HIDE);
        if (native) m_host.finish_window_animation(hwnd);
    } else {
        const bool prepared = native && m_host.prepare_window_animation(hwnd, flags);
        (void)show_window_cmd(hwnd, (flags & AW_ACTIVATE) != 0 ? SW_SHOW : SW_SHOWNA);
        if (!prepared || !m_host.run_window_animation(hwnd, time, flags)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(time));
        }
        if (prepared) m_host.finish_window_animation(hwnd);
    }
    set_last_error(0);
    m.set_return(1u);
}

// BOOL EndMenu(void): ends the calling thread's active menu. Measured: TRUE
// with the last error untouched, also when no menu is active (menu_track_probe
// "EndMenu()=1 err=dead"). The active menu is the thread's TrackPopupMenu popup
// (every nested TPM_RECURSE level closes) or else the menu bar AppKit shows for
// one of its windows, whose tracking is cancelled.
void User32ExtManager::impl_EndMenu(Marshaler& m) {
    const u32 tid = ThreadManager::get_current_thread_id_static();
    if (!end_thread_popup_menus(tid)) {
        for (const auto hwnd : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
            const auto owner = m_hwnd_mgr.owner_thread_id(hwnd);
            if (owner && *owner == tid && window_menu(hwnd) != 0 && m_host.cancel_menu_tracking(hwnd)) break;
        }
    }
    m.set_return(1u);
}

// BOOL HiliteMenuItem(HWND, HMENU, UINT uIDHiliteItem, UINT uHilite)
// Measured: a NULL or unknown window is ERROR_INVALID_WINDOW_HANDLE and an
// unknown menu ERROR_INVALID_MENU_HANDLE (both FALSE); otherwise TRUE. The
// item is looked up among hMenu's own items only (MF_BYCOMMAND does not
// search submenus here), and an item that is not there changes nothing;
// hMenu need not be the window's menu. MF_HILITE sets the item's
// MFS_HILITE state, its absence clears it; a change sets the last error to
// 0, no change leaves it. The macOS menu bar has no programmatic
// highlight of a top-level title, so the state is the Win32 one only.
void User32ExtManager::impl_HiliteMenuItem(Marshaler& m) {
    constexpr u32 MF_BYPOSITION = 0x400, MF_HILITE = 0x80;
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const u32 hmenu = static_cast<u32>(m.arg(1));
    const u32 item = m.arg32(2);
    const u32 how = m.arg32(3);
    if (hwnd == windowing::NULL_HWND || !m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (!is_menu_handle(hmenu)) {
        set_last_error(error_codes::ERROR_INVALID_MENU_HANDLE);
        m.set_return(0u);
        return;
    }
    MenuRecord* rec = menu_record(hmenu);
    if (rec != nullptr) {
        MenuItemRecord* target = nullptr;
        if ((how & MF_BYPOSITION) != 0) {
            if (item < rec->items.size()) target = &rec->items[item];
        } else {
            for (auto& it : rec->items) {
                if (it.id == item && it.submenu == 0) { target = &it; break; }
            }
        }
        if (target != nullptr) {
            const u32 before = target->state;
            if ((how & MF_HILITE) != 0) target->state |= MF_HILITE;
            else target->state &= ~MF_HILITE;
            if (target->state != before) set_last_error(0);
        }
    }
    m.set_return(1u);
}

namespace {

void user32_GetWindowModuleFileNameW(Marshaler& m, User32ExtManager& mgr) { mgr.impl_GetWindowModuleFileName(m, true); }
void user32_GetWindowModuleFileNameA(Marshaler& m, User32ExtManager& mgr) { mgr.impl_GetWindowModuleFileName(m, false); }

using Mgr = User32ExtManager;
constexpr ExportRow<Mgr> kWindowTaskExports[] = {
    row<Mgr, &Mgr::impl_EndTask>("EndTask", 0, 12),
    row<Mgr, &Mgr::impl_LockWorkStation>("LockWorkStation", 0, 0),
    row<Mgr, user32_GetWindowModuleFileNameW>("GetWindowModuleFileNameW", 0, 12),
    row<Mgr, user32_GetWindowModuleFileNameA>("GetWindowModuleFileNameA", 0, 12),
    row<Mgr, user32_GetWindowModuleFileNameA>("GetWindowModuleFileName", 0, 12),
    row<Mgr, &Mgr::impl_IsGUIThread>("IsGUIThread", 0, 4),
    row<Mgr, &Mgr::impl_AnimateWindow>("AnimateWindow", 0, 12),
    row<Mgr, &Mgr::impl_EndMenu>("EndMenu", 0, 0),
    row<Mgr, &Mgr::impl_HiliteMenuItem>("HiliteMenuItem", 0, 16),
};

}  // namespace

void add_user32_ext_exports_window_tasks(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kWindowTaskExports, mgr);
}

}  // namespace vitreo::winapi::user32
