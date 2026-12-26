// SPDX-License-Identifier: LGPL-2.1-only

/// @file mouse_capture.cpp
/// @brief Mouse capture: SetCapture and ReleaseCapture.
///
/// Hands the calling queue's mouse capture to a window or releases it: the
/// window that held it receives WM_CAPTURECHANGED and the host pointer grab
/// follows.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/system/time.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

// =============================================================================
// ReleaseCapture
// =============================================================================




void User32ExtManager::impl_ReleaseCapture(Marshaler& m) {
    // BOOL ReleaseCapture(void). s2msg_input_probe: releasing sends the old
    // capture window WM_CAPTURECHANGED (lParam NULL) and sets the last error
    // to 0; with no capture it is TRUE with the last error untouched.
    const windowing::HWND old = m_hwnd_mgr.get_capture();
    if (old != windowing::NULL_HWND && window_in_caller_queue(old)) {
        set_queue_mouse_capture(windowing::NULL_HWND);
        set_last_error(0);
    }
    VITREO_TRACE("[u32ext] ReleaseCapture() old=0x%x\n", old);
    m.set_return(1); // TRUE
}

void User32ExtManager::impl_SetCapture(Marshaler& m) {
    // HWND SetCapture(HWND hWnd)
    //
    // Learn: the window then receives every mouse message until capture is
    // released, wherever the pointer goes. The event pump does the routing, so
    // it has to be told; recording the handle here alone left capture inert.
    //
    // s2msg_input_probe: an invalid window fails with
    // ERROR_INVALID_WINDOW_HANDLE; success sets the last error to 0 and
    // returns the previous capture of the caller's queue; the window losing
    // capture receives WM_CAPTURECHANGED with lParam = the new capture
    // window (setcapture_second_prev_first: capturechanged=1,
    // lparam_is_second=1). SetCapture(NULL) releases.
    auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    if (hwnd != windowing::NULL_HWND && !m_hwnd_mgr.is_valid(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    const windowing::HWND old = m_hwnd_mgr.get_capture();
    const windowing::HWND prev = window_in_caller_queue(old) ? old : 0;
    set_queue_mouse_capture(hwnd);
    // Setting capture clears the last error (setcapture_prev_none err=0);
    // SetCapture(NULL) with nothing captured leaves it (setcapture_null).
    if (hwnd != windowing::NULL_HWND || old != windowing::NULL_HWND) set_last_error(0);
    VITREO_TRACE("[u32ext] SetCapture(0x%x) -> prev=0x%x\n", hwnd, prev);
    m.set_return(prev);
}

void User32ExtManager::set_queue_mouse_capture(windowing::HWND hwnd, bool notify_same) {
    const windowing::HWND old = m_hwnd_mgr.get_capture();
    if (hwnd == windowing::NULL_HWND) {
        m_hwnd_mgr.release_capture();
    } else {
        (void)m_hwnd_mgr.set_capture(hwnd);
    }
    m_host.set_mouse_capture(hwnd);
    if (old != windowing::NULL_HWND && old != hwnd) {
        if (const auto owner = m_hwnd_mgr.owner_thread_id(old)) m_queue.notify_thread(*owner);
    }
    constexpr u32 WM_CAPTURECHANGED = 0x0215;
    if (old != windowing::NULL_HWND && (old != hwnd || notify_same) && m_msgsend_mgr != nullptr &&
        m_hwnd_mgr.is_valid(old)) {
        (void)m_msgsend_mgr->send_message(old, WM_CAPTURECHANGED, 0,
                                          static_cast<u64>(hwnd));
    }
    if (old != windowing::NULL_HWND && hwnd == windowing::NULL_HWND &&
        m_hwnd_mgr.get_capture() == windowing::NULL_HWND) {
        post_mouse_move_after_release();
    }
}

void User32ExtManager::post_mouse_move_after_release() {
    windowing::Point screen;
    cursor_host().get_native_cursor_pos(screen.x, screen.y);
    const auto target = m_hwnd_mgr.window_from_point(screen);
    if (target == windowing::NULL_HWND || target == windowing::HWND_DESKTOP) return;
    const auto origin = is_virtual_fullscreen_window(target)
        ? windowing::Point{0, 0} : client_origin_to_desktop(m_hwnd_mgr, target);
    windowing::MSG move{};
    move.hwnd = target;
    move.message = windowing::WM::MOUSEMOVE;
    move.wParam = mouse_message_key_flags();
    move.lParam = (static_cast<u64>(static_cast<u16>(screen.y - origin.y)) << 16) |
                  static_cast<u16>(screen.x - origin.x);
    move.time = tick_count32();
    move.pt = screen;
    move.cursor_hwnd = target;
    move.target_thread_id = m_hwnd_mgr.owner_thread_id(target).value_or(0);
    // A capture release refreshes the queue's pointer target without new raw input.
    (void)m_queue.post_input_unfiltered(move, false);
}

void User32ExtManager::cancel_mouse_mode() {
    // Learn WM_CANCELMODE: DefWindowProc cancels internal menu processing
    // (the thread's popup menu; measured: the menu ends, menu_track_probe
    // "notify WM_CANCELMODE") and releases the mouse capture.
    (void)end_thread_popup_menus(ThreadManager::get_current_thread_id_static());
    if (window_in_caller_queue(m_hwnd_mgr.get_capture())) {
        set_queue_mouse_capture(windowing::NULL_HWND);
    }
}

// DefWindowProc's caption-button press (ncinput_probe "nc-close-*"): it holds
// the capture and takes every mouse message, delivering none, until the left
// button comes up; then the window gets WM_CAPTURECHANGED (lParam NULL),
// before any WM_SYSCOMMAND. No WM_MSGFILTER hook call is made.
std::optional<windowing::Point> User32ExtManager::track_nc_button(windowing::HWND hwnd) {
    constexpr u32 WM_MOUSEFIRST = 0x0200, WM_LBUTTONUP = 0x0202, WM_MOUSELAST = 0x020E;
    if (m_msgloop_mgr == nullptr || !m_hwnd_mgr.is_valid(hwnd)) return std::nullopt;
    set_queue_mouse_capture(hwnd);
    std::optional<windowing::Point> release;
    windowing::MSG msg{};
    while (m_hwnd_mgr.get_capture() == hwnd &&
           m_msgloop_mgr->get_message(msg, 0, WM_MOUSEFIRST, WM_MOUSELAST)) {
        if (msg.message == WM_LBUTTONUP) {
            release = msg.pt;
            break;
        }
    }
    if (msg.message == windowing::WM::QUIT) {
        m_queue.post_quit(static_cast<int>(msg.wParam), ThreadManager::get_current_thread_id_static());
    }
    if (m_hwnd_mgr.get_capture() == hwnd) {
        set_queue_mouse_capture(windowing::NULL_HWND);
    }
    return release;
}

} // namespace vitreo::winapi::user32
