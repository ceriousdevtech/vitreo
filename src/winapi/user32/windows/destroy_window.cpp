// SPDX-License-Identifier: LGPL-2.1-only

/// @file destroy_window.cpp
/// @brief DestroyWindow: WindowManager::destroy_window and destroy_tree.
///
/// Tears down a window and its descendants in the order Windows sends
/// WM_DESTROY / WM_NCDESTROY, and sends WM_PARENTNOTIFY up the parent chain
/// (send_parent_notify), which window creation uses as well. The windows of a
/// thread that ends go without messages (destroy_thread_windows).

#include "window.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/hwnd_registry.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <functional>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline user32 {

// -----------------------------------------------------------------------------
// destroy_window
// -----------------------------------------------------------------------------

void WindowManager::send_parent_notify(windowing::HWND hwnd, u32 event) {
    // Learn WM_PARENTNOTIFY: sent to the parent of a child window being
    // created or destroyed, and on up the chain; a window with
    // WS_EX_NOPARENTNOTIFY stops it (measured, s1win_msgseq2_probe
    // create_child_hidden / create_child_noparentnotify, s1win_msgseq_probe
    // destroy_child: wParam = MAKEWPARAM(event, child id), lParam = child).
    constexpr u32 kWsExNoParentNotify = 0x00000004u;
    const windowing::WindowData* child = m_hwnd_mgr.find(hwnd);
    if (!child) return;
    const u64 wparam = static_cast<u64>(event & 0xFFFFu) |
                       (static_cast<u64>(child->ctrl_id & 0xFFFFu) << 16);
    windowing::HWND cur = hwnd;
    for (u32 guard = 0; guard < 256; ++guard) {
        const windowing::WindowData* w = m_hwnd_mgr.find(cur);
        if (!w || (w->style & windowing::WS::CHILD) == 0 ||
            (w->ex_style & kWsExNoParentNotify) != 0) {
            return;
        }
        const windowing::HWND parent = w->parent;
        const windowing::WindowData* p = m_hwnd_mgr.find(parent);
        if (!p) return;
        if (m_wndproc_callback && p->wndproc != 0) {
            (void)m_wndproc_callback(parent, 0x0210u /* WM_PARENTNOTIFY */,
                                     wparam, static_cast<u64>(hwnd), p->wndproc);
        }
        cur = parent;
    }
}

bool WindowManager::destroy_window(windowing::HWND hwnd) {
    // Desktop / NULL HWND cannot be destroyed (matches Windows behaviour).
    if (hwnd == windowing::NULL_HWND || hwnd == windowing::HWND_DESKTOP) {
        if (hwnd == windowing::NULL_HWND) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        }
        return false;
    }

    // 1. Find window
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        if (std::getenv("VITREO_WIN_DIAG"))
            fprintf(stderr, "[destroy] wm: hwnd=0x%x NOT in hwnd_mgr — bridge removal still attempted\n", hwnd);
        // The HWND is gone from the manager but its native view may still be
        // mapped (e.g. a stale reference, or it was only ever a Cocoa control).
        // Remove the native view anyway so it can't linger on screen.
        m_bridge.destroy_window(hwnd);
        // Measured (s1win_msgseq_probe destroy_again): an invalid or already
        // destroyed window is ERROR_INVALID_WINDOW_HANDLE.
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }

    // The order is measured (s1win_msgseq_probe destroy_child /
    // destroy_popup_visible, s1win_msgseq2_probe destroy_*):
    //  1. WM_PARENTNOTIFY(WM_DESTROY) up the parent chain;
    //  2. a visible window is hidden: a child by ShowWindow(SW_HIDE), a
    //     top-level window by SetWindowPos(SWP_HIDEWINDOW | SWP_NOACTIVATE |
    //     SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE), without WM_SHOWWINDOW;
    //  3. owned windows are destroyed completely;
    //  4. WM_DESTROY to the window and then every descendant (pre-order);
    //  5. WM_NCDESTROY to the descendants and then the window (post-order).
    send_parent_notify(hwnd, static_cast<u32>(windowing::WM::DESTROY));
    win = m_hwnd_mgr.find(hwnd);
    if (!win) return true;

    if ((win->style & windowing::WS::VISIBLE) != 0 && m_ops.show && m_ops.set_pos) {
        if ((win->style & windowing::WS::CHILD) != 0) {
            (void)m_ops.show(hwnd, windowing::SW::HIDE);
        } else {
            constexpr u32 kHide = 0x0080u | 0x0010u | 0x0004u | 0x0002u | 0x0001u;
            m_ops.set_pos(hwnd, 0, 0, 0, 0, kHide);
        }
        win = m_hwnd_mgr.find(hwnd);
        if (!win) return true;
    }

    if (m_destroy_activation_callback) {
        m_destroy_activation_callback(hwnd);
        win = m_hwnd_mgr.find(hwnd);
        if (!win) return true;
    }

    const bool is_top_level =
        win->parent == windowing::HWND_DESKTOP ||
        win->parent == windowing::NULL_HWND;

    // Owned top-level windows go first, each destroyed completely.
    for (windowing::HWND candidate : m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
        if (candidate == hwnd) continue;
        const windowing::WindowData* top = m_hwnd_mgr.find(candidate);
        if (top && top->owner == hwnd) {
            (void)destroy_window(candidate);
        }
    }
    if (!m_hwnd_mgr.find(hwnd)) return true;

    destroy_tree(hwnd);

    if (is_top_level && m_lifecycle_callback) {
        m_lifecycle_callback(false, hwnd);
    }
    return true;
}

void WindowManager::destroy_tree(windowing::HWND root) {
    auto post = [&](windowing::HWND h, u32 msg) {
        windowing::MSG queued{};
        queued.hwnd = h;
        queued.message = msg;
        m_queue.post(queued);
    };
    // WM_DESTROY, pre-order. The tree is re-read at each level: a window
    // procedure may create or destroy windows while handling WM_DESTROY.
    std::vector<windowing::HWND> stack{root};
    while (!stack.empty()) {
        const windowing::HWND h = stack.back();
        stack.pop_back();
        const windowing::WindowData* w = m_hwnd_mgr.find(h);
        if (!w) continue;
        const u64 proc = w->wndproc;
        if (m_wndproc_callback && proc != 0) {
            (void)m_wndproc_callback(h, static_cast<u32>(windowing::WM::DESTROY), 0, 0, proc);
        } else {
            post(h, windowing::WM::DESTROY);
        }
        const auto kids = m_hwnd_mgr.enum_children(h);
        for (auto it = kids.rbegin(); it != kids.rend(); ++it) stack.push_back(*it);
    }

    free_tree(root);
}

void WindowManager::free_tree(windowing::HWND root) {
    // WM_NCDESTROY, post-order: every descendant before its parent, then the
    // native object and the HWND are freed.
    const windowing::WindowData* w = m_hwnd_mgr.find(root);
    if (!w) return;
    for (const windowing::HWND kid : m_hwnd_mgr.enum_children(root)) free_tree(kid);
    w = m_hwnd_mgr.find(root);
    if (!w) return;
    const u64 proc = w->wndproc;
    if (m_wndproc_callback && proc != 0) {
        (void)m_wndproc_callback(root, static_cast<u32>(windowing::WM::NCDESTROY), 0, 0, proc);
    } else {
        windowing::MSG queued{};
        queued.hwnd = root;
        queued.message = windowing::WM::NCDESTROY;
        m_queue.post(queued);
    }
    if (m_hwnd_mgr.find(root)) free_window(root);
}

void WindowManager::free_window(windowing::HWND hwnd) {
    // For a top-level window this closes the NSWindow; for a child
    // control it removes the NSView from its superview.
    m_bridge.destroy_window(hwnd);
    // Per-window USER state kept outside WindowData (properties, menus).
    if (m_destroyed_callback) m_destroyed_callback(hwnd);
    // Measured (winevent_sequence_probe): EVENT_OBJECT_DESTROY for each
    // destroyed window, after the HIDE of a visible one.
    constexpr u32 EVENT_OBJECT_DESTROY = 0x8001u;
    raise_win_event(EVENT_OBJECT_DESTROY, hwnd);
    m_hwnd_mgr.destroy(hwnd);
    ipc::hwnd_registry_unpublish(static_cast<u32>(hwnd));
}

void WindowManager::destroy_thread_windows(u32 thread_id) {
    // Measured (tools/oracle_probe/thread_exit_windows_probe): whether the
    // thread returns, calls ExitThread or is terminated, by the time its
    // handle is signaled
    //  - every window it created is gone (in no fixed order), each with
    //    EVENT_OBJECT_HIDE (if visible) and EVENT_OBJECT_DESTROY;
    //  - none of them, and no parent or owner, received a message;
    //  - a window of another thread that one of them owned lives on, without
    //    an owner, still visible;
    //  - a child window of another thread is hidden with its parent and goes
    //    when its own thread next handles messages, which brings it
    //    WM_NCDESTROY alone.
    // The window class can be unregistered right away.
    std::vector<windowing::HWND> windows;
    m_hwnd_mgr.for_each_window([&](windowing::HWND hwnd,
                                   const windowing::WindowData& window) {
        if (window.owner_thread_id == thread_id) windows.push_back(hwnd);
    });
    if (windows.empty()) return;
    std::sort(windows.begin(), windows.end(), std::greater<>{});
    if (m_thread_windows_callback) m_thread_windows_callback(windows);

    const auto theirs = [&](windowing::HWND hwnd) {
        return std::binary_search(windows.begin(), windows.end(), hwnd,
                                  std::greater<>{});
    };
    for (const windowing::HWND top :
         m_hwnd_mgr.enum_children(windowing::HWND_DESKTOP)) {
        windowing::WindowData* window = m_hwnd_mgr.find(top);
        if (window && !theirs(top) && theirs(window->owner)) {
            window->owner = windowing::NULL_HWND;
        }
    }
    for (const windowing::HWND hwnd : windows) {
        const windowing::WindowData* window = m_hwnd_mgr.find(hwnd);
        if (!window) continue;
        const bool visible = (window->style & windowing::WS::VISIBLE) != 0;
        const bool top_level = window->parent == windowing::HWND_DESKTOP ||
                               window->parent == windowing::NULL_HWND;
        for (const windowing::HWND kid : m_hwnd_mgr.enum_children(hwnd)) {
            const std::optional<u32> owner = m_hwnd_mgr.owner_thread_id(kid);
            if (theirs(kid) || !owner) continue;
            (void)m_queue.notify_thread_send(thread_id, *owner, [this, kid] {
                free_tree(kid);
                return u64{0};
            });
        }
        constexpr u32 EVENT_OBJECT_HIDE = 0x8003u;
        if (visible) raise_win_event(EVENT_OBJECT_HIDE, hwnd);
        free_window(hwnd);
        if (top_level && m_lifecycle_callback) m_lifecycle_callback(false, hwnd);
    }
}

} // namespace vitreo::winapi::user32
