// SPDX-License-Identifier: LGPL-2.1-only

/// @file handle_control_message_intercept_common.cpp
/// @brief MessageSendManager::handle_control_message -- control messages answered
///        before the window procedure.
///
/// Messages for the built-in and common controls that the runtime answers from
/// its own control state: button (BM_*), progress bar (PBM_*), rebar (RB_*),
/// toolbar (TB_*), WM_SETFONT / WM_GETFONT and the edit text limit, plus the
/// static-control image helpers show_static_icon and size_static_to_image.

#include "message_send.hpp"
#include "static_image_layout.hpp"
#include "winapi/user32/dialogs/dialog_ui_state.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include <cstdlib>
#include <cwctype>
#include <mutex>
#include <algorithm>
#include <string>
#include <cstdio>
#include <vector>

namespace vitreo::winapi::inline user32 {

// -----------------------------------------------------------------------------
// handle_control_message -- intercept common control messages
// -----------------------------------------------------------------------------

bool MessageSendManager::show_static_icon(windowing::HWND hwnd, u64 icon) {
    // An SS_ICON static draws its icon (Learn: STM_SETIMAGE / STM_SETICON).
    u32 w = 0, h = 0;
    std::vector<u8> rgba;
    if (!m_icon_rgba_query || !m_icon_rgba_query(icon, w, h, rgba)) return false;
    return m_bridge.set_control_image_rgba(hwnd, w, h, rgba);
}

void MessageSendManager::size_static_to_image(windowing::HWND hwnd, i32 image_w,
                                              i32 image_h) {
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) return;
    const windowing::Rect next = static_image_window_rect(
        win->rect, win->client_rect, win->style, image_w, image_h);
    if (next.left == win->rect.left && next.top == win->rect.top &&
        next.right == win->rect.right && next.bottom == win->rect.bottom) {
        return;
    }
    const i32 border_w = win->rect.width() - win->client_rect.width();
    const i32 border_h = win->rect.height() - win->client_rect.height();
    win->rect = next;
    win->client_rect.right = win->client_rect.left + next.width() - border_w;
    win->client_rect.bottom = win->client_rect.top + next.height() - border_h;
    VITREO_TRACE("[send] static 0x%x sized to its %dx%d image -> (%d,%d,%d,%d)\n",
                 hwnd, image_w, image_h, next.left, next.top, next.right,
                 next.bottom);
    (void)m_bridge.set_control_frame(hwnd, next);
}

// comctl32 v6 progress bar messages (PBM_GETRANGE .. PBM_GETSTATE) for a
// progress control; false when msg is not one of them.
bool MessageSendManager::control_progress_v6(
    windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, u64& result
) {
    switch (msg) {
    case PBM_GETRANGE: {
        // wParam TRUE: low limit, FALSE: high limit. PBRANGE is filled by
        // dispatch_progress_range when a Marshaler is available.
        std::lock_guard lock(m_control_state_mutex);
        const auto& state = m_progress_state[hwnd];
        result = static_cast<u32>(wParam != 0 ? state.minimum : state.maximum);
        if (lParam != 0) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!PBM_GETRANGE: PBRANGE output on a cross-thread send\n");
            });
        }
        return true;
    }
    case PBM_SETBARCOLOR:
    case PBM_SETBKCOLOR: {
        std::lock_guard lock(m_control_state_mutex);
        auto& state = m_progress_state[hwnd];
        u32& color = (msg == PBM_SETBARCOLOR) ? state.bar_color : state.bk_color;
        result = color;  // previous color, or CLR_DEFAULT
        color = static_cast<u32>(lParam);
        return true;
    }
    case PBM_GETBARCOLOR:
    case PBM_GETBKCOLOR: {
        std::lock_guard lock(m_control_state_mutex);
        const auto& state = m_progress_state[hwnd];
        result = (msg == PBM_GETBARCOLOR) ? state.bar_color : state.bk_color;
        return true;
    }
    case PBM_GETSTEP: {
        std::lock_guard lock(m_control_state_mutex);
        result = static_cast<u32>(m_progress_state[hwnd].step);
        return true;
    }
    case PBM_SETSTATE: {
        std::lock_guard lock(m_control_state_mutex);
        auto& state = m_progress_state[hwnd];
        result = state.state;  // previous state
        state.state = static_cast<u32>(wParam);
        if (state.state != PBST_NORMAL) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!PBM_SETSTATE: error/paused bar coloring (state is kept)\n");
            });
        }
        return true;
    }
    case PBM_GETSTATE: {
        std::lock_guard lock(m_control_state_mutex);
        result = m_progress_state[hwnd].state;
        return true;
    }
    default:
        break;
    }
    return false;
}

// BM_SETCHECK. Measured (tests/oracle_data/radio_focus_probe{32,64}.expected,
// "bm_setcheck" rows, x86 = x64): on a radio button (BS_RADIOBUTTON or
// BS_AUTORADIOBUTTON) any nonzero state reads back BST_CHECKED, and the
// class procedure sets WS_TABSTOP when the button becomes checked and clears
// it when unchecked, without WM_STYLECHANGING/WM_STYLECHANGED; the other
// radio buttons of the group are not touched (an auto radio button clears
// them only when clicked). Check boxes keep their WS_TABSTOP.
bool MessageSendManager::control_button_set_check(windowing::HWND hwnd, u64 wParam, u64& result) {
    u32 check = static_cast<u32>(wParam);
    VITREO_TRACE( "[send] BM_SETCHECK hwnd=0x%x check=%u\n", hwnd, check);
    constexpr u32 kBsTypeMask = 0x0F, kBsRadioButton = 0x4, kBsAutoRadioButton = 0x9,
                  kWsTabStop = 0x00010000;
    const auto is_button = [](const windowing::WindowData& w) {
        constexpr std::wstring_view kButton = L"button";
        const std::wstring_view cls = w.control_class_name();
        if (cls.size() != kButton.size()) return false;
        for (usize i = 0; i < cls.size(); ++i) {
            if (std::towlower(static_cast<wint_t>(cls[i])) != static_cast<wint_t>(kButton[i])) return false;
        }
        return true;
    };
    if (windowing::WindowData* win = m_hwnd_mgr.find(hwnd); win != nullptr && is_button(*win)) {
        const u32 type = win->style & kBsTypeMask;
        if (type == kBsRadioButton || type == kBsAutoRadioButton) {
            check = check != BST_UNCHECKED ? BST_CHECKED : BST_UNCHECKED;
            if (check == BST_CHECKED) win->style |= kWsTabStop;
            else win->style &= ~kWsTabStop;
        }
    }
    {
        std::lock_guard lock(m_control_state_mutex);
        m_button_check_state[hwnd] = check;
    }
    // Update Cocoa button state
    m_bridge.set_button_state(hwnd, check);
    result = 0;
    return true;
}

// BM_CLICK (Learn: "causes the button to receive the WM_LBUTTONDOWN and
// WM_LBUTTONUP messages, and the button's parent window to receive a
// BN_CLICKED notification code"). Measured, tools/oracle_probe/
// button_click_icon_probe.c and radio_focus_probe.c "bm_click" (x86 = x64):
// the button receives WM_LBUTTONDOWN then WM_LBUTTONUP, wParam and lParam 0,
// and its class procedure does the rest (control_button_mouse): the focus,
// BM_SETSTATE, the auto check and the parent's WM_COMMAND, synchronously,
// before SendMessage returns; every button type notifies, group box and
// owner-draw included, and an inactive window makes no difference; a
// disabled button receives nothing and nothing is sent. The result is 0.
bool MessageSendManager::control_button_click(windowing::HWND hwnd, u64& result) {
    constexpr u32 kWmLButtonDown = 0x0201, kWmLButtonUp = 0x0202;
    result = 0;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || !win->enabled) return true;
    (void)send_message(hwnd, kWmLButtonDown, 0, 0);
    (void)send_message(hwnd, kWmLButtonUp, 0, 0);
    return true;
}

// The click's state change of an auto button (BM_CLICK and the button-up,
// dialog_keyboard_probe "BM_CLICK", radio_focus_probe "lbuttondown_up"): an
// auto check box gets BM_SETCHECK with its next state (an auto 3-state box
// unchecked -> checked -> indeterminate -> unchecked); an auto radio button
// BM_SETCHECK(BST_CHECKED), then the other radio buttons of its group
// BM_SETCHECK(BST_UNCHECKED). Other types keep their state.
void MessageSendManager::button_auto_check(windowing::HWND hwnd) {
    constexpr u32 kBsTypeMask = 0x0F, kBsAutoCheckBox = 0x3, kBsAuto3State = 0x6,
                  kBsRadioButton = 0x4, kBsAutoRadioButton = 0x9, kWsGroup = 0x00020000;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return;
    const u32 type = win->style & kBsTypeMask;
    if (type == kBsAutoCheckBox || type == kBsAuto3State) {
        const u64 now = send_message(hwnd, BM_GETCHECK, 0, 0);
        const u64 next = type == kBsAutoCheckBox
            ? (now == BST_CHECKED ? BST_UNCHECKED : BST_CHECKED)
            : (now == BST_UNCHECKED ? BST_CHECKED
                                    : now == BST_CHECKED ? BST_INDETERMINATE : BST_UNCHECKED);
        (void)send_message(hwnd, BM_SETCHECK, next, 0);
        return;
    }
    if (type != kBsAutoRadioButton) return;
    (void)send_message(hwnd, BM_SETCHECK, BST_CHECKED, 0);
    win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return;
    // The group: from the last WS_GROUP sibling at or before the button up
    // to (not including) the next WS_GROUP sibling.
    const std::vector<windowing::HWND> siblings = m_hwnd_mgr.enum_children(win->parent);
    auto at = std::find(siblings.begin(), siblings.end(), hwnd);
    if (at == siblings.end()) return;
    auto first = at;
    while (first != siblings.begin()) {
        const windowing::WindowData* w = m_hwnd_mgr.find(*first);
        if (w != nullptr && (w->style & kWsGroup) != 0) break;
        --first;
    }
    for (auto it = first; it != siblings.end(); ++it) {
        const windowing::WindowData* w = m_hwnd_mgr.find(*it);
        if (w == nullptr) continue;
        if (it != first && (w->style & kWsGroup) != 0) break;
        const u32 t = w->style & kBsTypeMask;
        if (*it != hwnd && (t == kBsRadioButton || t == kBsAutoRadioButton)) {
            (void)send_message(*it, BM_SETCHECK, BST_UNCHECKED, 0);
        }
    }
}

// Ends a click's tracking without a click (WM_CAPTURECHANGED, WM_KILLFOCUS):
// BM_SETSTATE(FALSE) when the button shows pushed, then, unless the capture
// already went elsewhere, ReleaseCapture.
void MessageSendManager::button_cancel_tracking(windowing::HWND hwnd, bool release_capture) {
    bool pushed = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (m_button_tracking.erase(hwnd) == 0) return;
        pushed = m_button_pushed.count(hwnd) != 0;
    }
    if (pushed) (void)send_message(hwnd, BM_SETSTATE, 0, 0);
    if (release_capture && m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) {
        m_capture_hook(windowing::NULL_HWND);
    }
}

// The Button class procedure's mouse messages. Measured with sent messages
// (tests/oracle_data/radio_focus_probe{32,64}.expected, x86 = x64, rows
// "bm_click", "lbuttondown_*", "lbutton_dblclk"):
//  * WM_LBUTTONDOWN: the button starts tracking (BM_GETSTATE reports 0x0060
//    until it ends), takes the focus (whose WM_SETFOCUS sends no radio
//    BN_CLICKED), gets BM_SETSTATE(TRUE) and the capture.
//  * WM_LBUTTONDBLCLK: BS_RADIOBUTTON, BS_OWNERDRAW and any BS_NOTIFY button
//    send their parent BN_DOUBLECLICKED (5) and do not track; the others
//    treat it as WM_LBUTTONDOWN.
//  * WM_MOUSEMOVE while tracking: BM_SETSTATE follows whether the point is
//    in the client area (only on a change).
//  * WM_LBUTTONUP while tracking: if pushed, BM_SETSTATE(FALSE) and the auto
//    check; the tracking ends and the capture is released
//    (WM_CAPTURECHANGED); if it was pushed, the parent gets BN_CLICKED. The
//    release point itself is not tested (a button-up outside that no
//    WM_MOUSEMOVE announced still clicks). Without tracking: nothing.
//  * WM_CAPTURECHANGED while tracking (another window took the capture):
//    BM_SETSTATE(FALSE), the tracking ends, no click.
// The result is 0.
bool MessageSendManager::control_button_mouse(windowing::HWND hwnd, u32 msg, u64 lParam, u64& result) {
    constexpr u32 kWmMouseMove = 0x0200, kWmLButtonDown = 0x0201, kWmLButtonUp = 0x0202,
                  kWmLButtonDblClk = 0x0203, kWmCaptureChanged = 0x0215, kWmMouseLeave = 0x02A3;
    constexpr u32 kBsTypeMask = 0x0F, kBsRadioButton = 0x4, kBsOwnerDraw = 0xB,
                  kBsNotify = 0x4000, kBnDoubleClicked = 5;
    result = 0;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return true;
    const u32 style = static_cast<u32>(win->style);
    const auto tracking = [&] {
        std::lock_guard lock(m_control_state_mutex);
        return m_button_tracking.count(hwnd) != 0;
    };
    const auto pushed = [&] {
        std::lock_guard lock(m_control_state_mutex);
        return m_button_pushed.count(hwnd) != 0;
    };
    switch (msg) {
    case kWmLButtonDblClk: {
        const u32 type = style & kBsTypeMask;
        if (type == kBsRadioButton || type == kBsOwnerDraw || (style & kBsNotify) != 0) {
            const windowing::HWND parent = win->parent;
            if (parent != windowing::NULL_HWND && parent != windowing::HWND_DESKTOP) {
                (void)send_message(parent, windowing::WM::COMMAND,
                                   (static_cast<u64>(kBnDoubleClicked) << 16) | (win->ctrl_id & 0xFFFFu),
                                   static_cast<u64>(hwnd));
            }
            return true;
        }
        [[fallthrough]];
    }
    case kWmLButtonDown:
        {
            std::lock_guard lock(m_control_state_mutex);
            m_button_tracking.insert(hwnd);
        }
        if (m_focus_hook) m_focus_hook(hwnd);
        (void)send_message(hwnd, BM_SETSTATE, 1, 0);
        if (m_capture_hook && m_hwnd_mgr.find(hwnd) != nullptr) m_capture_hook(hwnd);
        return true;
    case kWmMouseMove: {
        if (!tracking()) {
            // A command link draws hot while the pointer is over it, until
            // WM_MOUSELEAVE (comctl32 v6 tracks the leave itself).
            const u32 type = style & kBsTypeMask;
            if (m_common_controls_v6 && (type == 0xE || type == 0xF)) {
                bool changed = false;
                {
                    std::lock_guard lock(m_control_state_mutex);
                    changed = m_button_hot.insert(hwnd).second;
                }
                if (changed) invalidate_check_button(hwnd);
            }
            return true;
        }
        const i32 x = static_cast<i16>(lParam & 0xFFFFu);
        const i32 y = static_cast<i16>((lParam >> 16) & 0xFFFFu);
        const i32 w = win->client_rect.right - win->client_rect.left;
        const i32 h = win->client_rect.bottom - win->client_rect.top;
        const bool inside = x >= 0 && y >= 0 && x < w && y < h;
        if (inside != pushed()) (void)send_message(hwnd, BM_SETSTATE, inside ? 1 : 0, 0);
        return true;
    }
    case kWmLButtonUp: {
        if (!tracking()) return true;
        const bool click = pushed();
        if (click) {
            (void)send_message(hwnd, BM_SETSTATE, 0, 0);
            button_auto_check(hwnd);
        }
        {
            std::lock_guard lock(m_control_state_mutex);
            m_button_tracking.erase(hwnd);
        }
        if (m_hwnd_mgr.get_capture() == hwnd && m_capture_hook) m_capture_hook(windowing::NULL_HWND);
        win = m_hwnd_mgr.find(hwnd);
        if (!click || win == nullptr || win->parent == windowing::NULL_HWND ||
            win->parent == windowing::HWND_DESKTOP) {
            return true;
        }
        // MAKEWPARAM(LOWORD(id), BN_CLICKED = 0), lParam = the button.
        (void)send_message(win->parent, windowing::WM::COMMAND, win->ctrl_id & 0xFFFFu,
                           static_cast<u64>(hwnd));
        return true;
    }
    case kWmCaptureChanged:
        if (static_cast<windowing::HWND>(lParam) != hwnd) button_cancel_tracking(hwnd, false);
        return true;
    case kWmMouseLeave: {
        bool changed = false;
        {
            std::lock_guard lock(m_control_state_mutex);
            changed = m_button_hot.erase(hwnd) != 0;
        }
        if (changed) invalidate_check_button(hwnd);
        return true;
    }
    default:
        return false;
    }
}

// WM_SETFOCUS / WM_KILLFOCUS through the Button class procedure. Measured
// (tests/oracle_data/radio_focus_probe{32,64}.expected, x86 = x64), alike
// for SetFocus and for a bare SendMessage(WM_SETFOCUS), whoever holds the
// capture:
//  * BM_GETSTATE's BST_FOCUS follows these messages (set by WM_SETFOCUS even
//    when the focus did not move, cleared by WM_KILLFOCUS).
//  * A BS_NOTIFY button sends its parent WM_COMMAND BN_SETFOCUS (6) /
//    BN_KILLFOCUS (7), every button type.
//  * An unchecked BS_RADIOBUTTON or BS_AUTORADIOBUTTON then sends its parent
//    WM_COMMAND BN_CLICKED; it does not check itself (the auto radio button
//    neither), a checked one sends nothing. The focus a click's button-down
//    takes sends no BN_CLICKED ("bm_click", "lbuttondown_up").
//  * WM_KILLFOCUS during a click ends it (button_cancel_tracking) first.
// The result is 0.
bool MessageSendManager::control_button_focus(windowing::HWND hwnd, bool gained, u64& result) {
    constexpr u32 kBsTypeMask = 0x0F, kBsRadioButton = 0x4, kBsAutoRadioButton = 0x9,
                  kBsNotify = 0x4000, kBnSetFocus = 6, kBnKillFocus = 7, kBnClicked = 0;
    result = 0;
    bool tracking = false;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (gained) m_button_focused.insert(hwnd);
        else m_button_focused.erase(hwnd);
        tracking = m_button_tracking.count(hwnd) != 0;
    }
    // Losing the focus mid-click ends the click ("lbuttondown_focus_lost_up":
    // BM_SETSTATE(FALSE), ReleaseCapture, then BN_KILLFOCUS).
    if (!gained && tracking) button_cancel_tracking(hwnd, true);
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return true;
    const windowing::HWND parent = win->parent;
    const u32 style = static_cast<u32>(win->style);
    const u32 id = win->ctrl_id & 0xFFFFu;
    if (parent == windowing::NULL_HWND || parent == windowing::HWND_DESKTOP) return true;
    VITREO_TRACE("[send] button %s hwnd=0x%x style=0x%x\n", gained ? "WM_SETFOCUS" : "WM_KILLFOCUS",
                 hwnd, style);
    if ((style & kBsNotify) != 0) {
        (void)send_message(parent, windowing::WM::COMMAND,
                           (static_cast<u64>(gained ? kBnSetFocus : kBnKillFocus) << 16) | id,
                           static_cast<u64>(hwnd));
    }
    const u32 type = style & kBsTypeMask;
    if (!gained || tracking || (type != kBsRadioButton && type != kBsAutoRadioButton)) return true;
    u64 check = BST_UNCHECKED;
    (void)control_button_get_check(hwnd, check);
    if (check != BST_UNCHECKED) return true;
    win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return true;
    (void)send_message(win->parent, windowing::WM::COMMAND,
                       (static_cast<u64>(kBnClicked) << 16) | (win->ctrl_id & 0xFFFFu),
                       static_cast<u64>(hwnd));
    return true;
}

// BM_GETCHECK.
bool MessageSendManager::control_button_get_check(windowing::HWND hwnd, u64& result) {
    // Prefer live Cocoa NSButton state. BS_AUTORADIOBUTTON clicks update
    // AppKit before BN_CLICKED; the host-side map alone stays stale and
    // BM_GETCHECK then reports the pre-click state.
    u32 check = BST_UNCHECKED;
    const bool native = m_bridge.try_get_button_check(hwnd, check);
    std::lock_guard lock(m_control_state_mutex);
    if (native) {
        // The native button is two-state: a checked 3-state button set to
        // BST_INDETERMINATE stays indeterminate.
        auto it = m_button_check_state.find(hwnd);
        if (check != BST_UNCHECKED && it != m_button_check_state.end() &&
            it->second == BST_INDETERMINATE) {
            check = BST_INDETERMINATE;
        }
        m_button_check_state[hwnd] = check;
    } else {
        auto it = m_button_check_state.find(hwnd);
        check = (it != m_button_check_state.end()) ? it->second : BST_UNCHECKED;
    }
    VITREO_TRACE( "[send] BM_GETCHECK hwnd=0x%x -> %u\n", hwnd, check);
    result = check;
    return true;
}

// BM_GETSTATE.
bool MessageSendManager::control_button_get_state(windowing::HWND hwnd, u64& result) {
    u32 check = BST_UNCHECKED;
    const bool native = m_bridge.try_get_button_check(hwnd, check);
    {
        std::lock_guard lock(m_control_state_mutex);
        if (native) {
            m_button_check_state[hwnd] = check;
        } else {
            auto it = m_button_check_state.find(hwnd);
            check = (it != m_button_check_state.end()) ? it->second : BST_UNCHECKED;
        }
    }
    // BST_PUSHED (BM_SETSTATE) and BST_FOCUS (dialog_keyboard_probe B).
    result = check | button_state_flags(hwnd);
    return true;
}

// STM_SETICON.
bool MessageSendManager::control_static_set_icon(windowing::HWND hwnd, u64 wParam, u64& result) {
    // wParam = HICON. Some SS_BITMAP skins also arrive as STM_SETICON on
    // owner popups; try a Cocoa bitmap apply when the handle is a
    // registered BMP, otherwise acknowledge.
    u32 handle = static_cast<u32>(wParam);
    u32 prev_handle = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        auto& state = m_static_image_state[hwnd];
        prev_handle = state.icon;
        if (handle != 0) state.icon = handle;
    }
    VITREO_TRACE("[send] STM_SETICON hwnd=0x%x handle=0x%x\n",
                 hwnd, handle);
    if (handle != 0 && show_static_icon(hwnd, handle)) {
        i32 cx = 0, cy = 0;
        if (m_icon_size_query && m_icon_size_query(handle, cx, cy)) {
            size_static_to_image(hwnd, cx, cy);
        }
    } else if (handle != 0) {
        (void)m_bridge.set_control_bitmap(hwnd, handle);
    }
    result = prev_handle;
    return true;
}

// STM_SETIMAGE.
bool MessageSendManager::control_static_set_image(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result) {
    // wParam = IMAGE_BITMAP (0) or IMAGE_ICON (1), lParam = handle
    u32 image_type = static_cast<u32>(wParam);
    u32 handle = static_cast<u32>(lParam);
    u32 prev_handle = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        const auto& state = m_static_image_state[hwnd];
        prev_handle = (image_type == 1) ? state.icon : state.bitmap;
    }
    VITREO_TRACE( "[send] STM_SETIMAGE hwnd=0x%x type=%u handle=0x%x\n",
                 hwnd, image_type, handle);

    bool applied = false;
    if (image_type == 0) {
        // Compatibility: some installers briefly send NULL after setting an
        // SS_BITMAP image (e.g. transient load failure during startup).
        // Keep existing image instead of clearing to avoid flicker-out.
        if (handle == 0) {
            result = prev_handle;
            return true;
        }
        applied = m_bridge.set_control_bitmap(hwnd, handle);
        u32 gdi_w = 0, gdi_h = 0;
        std::vector<u8> gdi_rgba;
        if (!applied && m_bitmap_rgba_query && m_bitmap_rgba_query(handle, gdi_w, gdi_h, gdi_rgba)) {
            // An HBITMAP from GDI: show its pixels (Learn STM_SETIMAGE).
            applied = m_bridge.set_control_image_rgba(hwnd, gdi_w, gdi_h, gdi_rgba);
            if (applied) {
                {
                    std::lock_guard lock(m_control_state_mutex);
                    m_static_image_state[hwnd].bitmap = handle;
                }
                size_static_to_image(hwnd, static_cast<i32>(gdi_w), static_cast<i32>(gdi_h));
                result = prev_handle;
                return true;
            }
        }
        if (!applied) {
            // If the handle is unresolved, keep current image and report
            // success to prevent guests from clearing/retrying aggressively.
            result = prev_handle;
            return true;
        }
        {
            std::lock_guard lock(m_control_state_mutex);
            m_static_image_state[hwnd].bitmap = handle;
        }
        windowing::CocoaBridge::BitmapDims dims;
        if (m_bridge.get_bitmap_dims(handle, dims)) {
            size_static_to_image(hwnd, dims.width, dims.height);
        }
    } else if (image_type == 1) {
        {
            std::lock_guard lock(m_control_state_mutex);
            m_static_image_state[hwnd].icon = handle;
        }
        if (handle == 0) {
            (void)m_bridge.set_control_image_rgba(hwnd, 0, 0, {});
        } else if (show_static_icon(hwnd, handle)) {
            i32 cx = 0, cy = 0;
            if (m_icon_size_query && m_icon_size_query(handle, cx, cy)) {
                size_static_to_image(hwnd, cx, cy);
            }
        }
    }

    // Win32 returns the previous handle, not BOOL.
    result = prev_handle;
    return true;
}

// STM_GETIMAGE.
bool MessageSendManager::control_static_get_image(windowing::HWND hwnd, u64 wParam, u64& result) {
    // wParam = IMAGE_BITMAP (0) or IMAGE_ICON (1)
    u32 image_type = static_cast<u32>(wParam);
    std::lock_guard lock(m_control_state_mutex);
    auto it = m_static_image_state.find(hwnd);
    if (it == m_static_image_state.end()) {
        result = 0;
        return true;
    }
    result = (image_type == 1) ? it->second.icon : it->second.bitmap;
    VITREO_TRACE("[send] STM_GETIMAGE hwnd=0x%x type=%u -> 0x%llx\n",
                 hwnd, image_type, static_cast<unsigned long long>(result));
    return true;
}

// PBM_SETRANGE.
bool MessageSendManager::control_progress_set_range(windowing::HWND hwnd, u64 lParam, u64& result) {
    // LOWORD(lParam) = min, HIWORD(lParam) = max (16-bit values)
    u16 min_val = static_cast<u16>(lParam & 0xFFFF);
    u16 max_val = static_cast<u16>((lParam >> 16) & 0xFFFF);
    VITREO_TRACE( "[send] PBM_SETRANGE hwnd=0x%x min=%u max=%u\n",
                 hwnd, min_val, max_val);
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    result = static_cast<u16>(state.minimum) |
             (static_cast<u64>(static_cast<u16>(state.maximum)) << 16);
    state.minimum = min_val;
    state.maximum = max_val;
    state.position = std::clamp(state.position, state.minimum, state.maximum);
    const auto snapshot = state;
    lock.unlock();
    m_bridge.set_progress_range(hwnd, static_cast<double>(snapshot.minimum),
                                static_cast<double>(snapshot.maximum));
    m_bridge.set_progress_value(hwnd, static_cast<double>(snapshot.position));
    return true;
}

// PBM_SETRANGE32.
bool MessageSendManager::control_progress_set_range32(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result) {
    // wParam = min, lParam = max (32-bit values)
    i32 min_val = static_cast<i32>(wParam);
    i32 max_val = static_cast<i32>(lParam);
    VITREO_TRACE( "[send] PBM_SETRANGE32 hwnd=0x%x min=%d max=%d\n",
                 hwnd, min_val, max_val);
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    result = static_cast<u16>(state.minimum) |
             (static_cast<u64>(static_cast<u16>(state.maximum)) << 16);
    state.minimum = min_val;
    state.maximum = max_val;
    state.position = std::clamp(state.position, state.minimum, state.maximum);
    const auto snapshot = state;
    lock.unlock();
    m_bridge.set_progress_range(hwnd, static_cast<double>(snapshot.minimum),
                                static_cast<double>(snapshot.maximum));
    m_bridge.set_progress_value(hwnd, static_cast<double>(snapshot.position));
    return true;
}

// PBM_SETPOS.
bool MessageSendManager::control_progress_set_pos(windowing::HWND hwnd, u64 wParam, u64& result) {
    // wParam = new position
    i32 pos = static_cast<i32>(wParam);
    VITREO_TRACE( "[send] PBM_SETPOS hwnd=0x%x pos=%d\n", hwnd, pos);
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    result = static_cast<u32>(state.position);
    state.position = std::clamp(pos, state.minimum, state.maximum);
    const auto snapshot = state;
    lock.unlock();
    m_bridge.set_progress_value(hwnd, static_cast<double>(snapshot.position));
    return true;
}

// PBM_SETMARQUEE.
bool MessageSendManager::control_progress_set_marquee(windowing::HWND hwnd, u64 wParam, u64 lParam, u64& result) {
    // wParam = enable (BOOL: 1 to start marquee, 0 to stop)
    // lParam = update period in ms (we ignore -- Cocoa drives its own animation)
    bool enable = (wParam != 0);
    VITREO_TRACE("[send] PBM_SETMARQUEE hwnd=0x%x enable=%d period=%llu\n",
                 hwnd, enable ? 1 : 0,
                 static_cast<unsigned long long>(lParam));
    m_bridge.set_progress_marquee(hwnd, enable);
    result = 0;
    return true;
}

// PBM_DELTAPOS.
bool MessageSendManager::control_progress_delta_pos(windowing::HWND hwnd, u64 wParam, u64& result) {
    // wParam = delta to add to current position
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    const i32 delta = static_cast<i32>(wParam);
    result = static_cast<u32>(state.position);
    const i64 next = static_cast<i64>(state.position) + delta;
    state.position = static_cast<i32>(std::clamp(
        next, static_cast<i64>(state.minimum),
        static_cast<i64>(state.maximum)));
    VITREO_TRACE( "[send] PBM_DELTAPOS hwnd=0x%x delta=%d pos=%d\n",
                 hwnd, delta, state.position);
    const auto snapshot = state;
    lock.unlock();
    m_bridge.set_progress_value(hwnd, static_cast<double>(snapshot.position));
    return true;
}

// PBM_SETSTEP.
bool MessageSendManager::control_progress_set_step(windowing::HWND hwnd, u64 wParam, u64& result) {
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    result = static_cast<u32>(state.step);
    state.step = static_cast<i32>(wParam);
    VITREO_TRACE("[send] PBM_SETSTEP hwnd=0x%x step=%d\n", hwnd, state.step);
    return true;
}

// PBM_STEPIT.
bool MessageSendManager::control_progress_step_it(windowing::HWND hwnd, u64& result) {
    std::unique_lock lock(m_control_state_mutex);
    auto& state = m_progress_state[hwnd];
    result = static_cast<u32>(state.position);
    const i64 next = static_cast<i64>(state.position) + state.step;
    if (next > state.maximum) {
        state.position = state.minimum;
    } else if (next < state.minimum) {
        state.position = state.maximum;
    } else {
        state.position = static_cast<i32>(next);
    }
    VITREO_TRACE("[send] PBM_STEPIT hwnd=0x%x pos=%d step=%d\n",
                 hwnd, state.position, state.step);
    const auto snapshot = state;
    lock.unlock();
    m_bridge.set_progress_value(hwnd, static_cast<double>(snapshot.position));
    return true;
}

// WM_SETFONT.
bool MessageSendManager::control_set_font(windowing::HWND hwnd, u64 wParam, u64& result) {
    // wParam = HFONT handle, lParam = redraw flag
    auto font_handle = static_cast<Handle>(wParam);
    if (auto* win = window_data(hwnd)) win->hfont = wParam;
    const auto* fi = GdiManager::lookup_font(font_handle);
    static const bool win_diag_on = std::getenv("VITREO_WIN_DIAG") != nullptr;
    if (fi) {
        float pt = GdiManager::font_height_to_pt(fi->height);
        if (win_diag_on)
            fprintf(stderr, "[font] WM_SETFONT hwnd=0x%x font=0x%x -> pt=%.1f weight=%u\n",
                    hwnd, font_handle, pt, fi->weight);
        m_bridge.set_control_font_face(hwnd, fi->face_name, pt, fi->weight, fi->italic);
    } else {
        // font_handle == 0 (NULL) or unknown handle. In Win32 a NULL HFONT
        // means "use the default GUI font" -- the dense ~8-9pt MS Shell Dlg
        // that the app sized its control rects for. macOS controls default to
        // 13pt, which overflows those rects (truncated radio/checkbox labels).
        // Apply a matching compact font so labels fit the Win32 layout.
        if (win_diag_on)
            fprintf(stderr, "[font] WM_SETFONT hwnd=0x%x font=0x%x NULL/unknown -> default 11pt\n",
                    hwnd, font_handle);
        m_bridge.set_control_font(hwnd, 11.0f, 400, false);
    }
    result = 0;
    return true;
}

// EM_SETLIMITTEXT.
bool MessageSendManager::control_edit_set_limit_text(windowing::HWND hwnd, u64 wParam, u64& result) {
    // Learn: limits user-typed TCHARs only; wParam 0 → 0x7FFFFFFE
    // single-line, unlimited (0xFFFFFFFF) multiline. Does not truncate
    // existing text or WM_SETTEXT. Return value is unused.
    auto* win = m_hwnd_mgr.find(hwnd);
    if (!win) {
        return false;
    }
    constexpr u32 kEsMultiline = 0x0004;
    u32 limit = static_cast<u32>(wParam);
    if (limit == 0) {
        limit = (win->style & kEsMultiline) ? 0xFFFFFFFFu : 0x7FFFFFFEu;
    } else if ((win->style & kEsMultiline) == 0 && limit > 0x7FFFFFFEu) {
        limit = 0x7FFFFFFEu;
    }
    win->edit_text_limit = limit;
    result = 0;
    return true;
}

bool MessageSendManager::handle_control_message(
    windowing::HWND hwnd, u32 msg, u64 wParam, u64 lParam, u64& result
) {
    const auto* win = m_hwnd_mgr.find(hwnd);
    const auto class_eq = [&](std::wstring_view want) -> bool {
        if (!win || win->control_class_name().size() != want.size()) return false;
        for (usize i = 0; i < want.size(); ++i) {
            auto fold = [](wchar_t c) {
                return (c >= L'A' && c <= L'Z')
                           ? static_cast<wchar_t>(c - L'A' + L'a')
                           : c;
            };
            if (fold(win->control_class_name()[i]) != fold(want[i])) return false;
        }
        return true;
    };
    // The Rich Edit class procedure (control_richedit.cpp) owns its font,
    // text limit and every other message; nothing is answered for it here.
    if (class_eq(L"RICHEDIT50W") || class_eq(L"RichEdit20W") || class_eq(L"RichEdit20A") || class_eq(L"RICHEDIT")) {
        return false;
    }
    const bool is_progress = class_eq(L"msctls_progress32");
    // What a self-drawn check box or radio button shows changes with these.
    constexpr u32 kWmEnable = 0x000A, kWmSetFocus = 0x0007, kWmKillFocus = 0x0008, kBmSetStyle = 0x00F4;
    if (msg == BM_SETCHECK || msg == BM_SETSTATE || msg == kBmSetStyle || msg == WM_SETFONT ||
        msg == kWmEnable || msg == kWmSetFocus || msg == kWmKillFocus) {
        invalidate_check_button(hwnd);
    }

    // Progress bar messages added in comctl32 v6 (Learn PBM_*). Colors only
    // affect classic (unthemed) drawing; the host renders a themed bar, as
    // Windows does with visual styles, so they are state the caller reads
    // back. Handled before the switch: several share RB_* values.
    if (is_progress) {
        if (control_progress_v6(hwnd, msg, wParam, lParam, result)) return true;
    }

    // Handle progress bar messages
    switch (msg) {
    case BM_SETCHECK:
        return control_button_set_check(hwnd, wParam, result);
    case BM_GETCHECK:
        return control_button_get_check(hwnd, result);
    case BM_GETSTATE:
        return control_button_get_state(hwnd, result);
    case BM_CLICK:
        if (!class_eq(L"button")) break;
        return control_button_click(hwnd, result);
    case BM_SETSTATE:
        if (!class_eq(L"button")) break;
        return control_button_set_state(hwnd, wParam, result);
    case 0x0007:  // WM_SETFOCUS
    case 0x0008:  // WM_KILLFOCUS
        if (!class_eq(L"button")) break;
        return control_button_focus(hwnd, msg == 0x0007, result);
    case 0x0200:  // WM_MOUSEMOVE
    case 0x0201:  // WM_LBUTTONDOWN
    case 0x0202:  // WM_LBUTTONUP
    case 0x0203:  // WM_LBUTTONDBLCLK
    case 0x0215:  // WM_CAPTURECHANGED
    case 0x02A3:  // WM_MOUSELEAVE
        if (!class_eq(L"button")) break;
        return control_button_mouse(hwnd, msg, lParam, result);
    case BM_SETSTYLE:
        if (!class_eq(L"button")) break;
        return control_button_set_style(hwnd, wParam, lParam, result);
    case 0x0087:  // WM_GETDLGCODE
        if (control_get_dlg_code(hwnd, wParam, lParam, result)) return true;
        break;
    case 0x0127:  // WM_CHANGEUISTATE
    case 0x0128:  // WM_UPDATEUISTATE
    case 0x0129:  // WM_QUERYUISTATE
        // The control procedures leave these to DefWindowProc
        // (dialog_ui_state.cpp).
        return ui_state_message(
            m_hwnd_mgr,
            [this](windowing::HWND h, u32 m, u64 w, u64 l) { return send_message(h, m, w, l); },
            hwnd, msg, wParam, result);
    case 0x0170: // STM_SETICON
        return control_static_set_icon(hwnd, wParam, result);
    case 0x0172: // STM_SETIMAGE
        return control_static_set_image(hwnd, wParam, lParam, result);
    case 0x0173: // STM_GETIMAGE
        return control_static_get_image(hwnd, wParam, result);
    case PBM_SETRANGE:
        if (!is_progress) break;
        return control_progress_set_range(hwnd, lParam, result);
    case PBM_SETRANGE32:
        if (!is_progress) break;
        return control_progress_set_range32(hwnd, wParam, lParam, result);
    case PBM_SETPOS:
        if (!is_progress) break;
        return control_progress_set_pos(hwnd, wParam, result);
    case PBM_GETPOS: {
        if (!is_progress) break;
        std::lock_guard lock(m_control_state_mutex);
        result = static_cast<u32>(m_progress_state[hwnd].position);
        return true;
    }
    case PBM_SETMARQUEE:
        // 0x040A is also RB_INSERTBANDW: rebars are control_rebar.cpp's.
        if (!is_progress) break;
        return control_progress_set_marquee(hwnd, wParam, lParam, result);
    case PBM_DELTAPOS:
        if (!is_progress) break;
        return control_progress_delta_pos(hwnd, wParam, result);
    case PBM_SETSTEP: {
        // 0x0404 is also RB_SETBARINFO: rebars are control_rebar.cpp's.
        if (!is_progress) break;
        return control_progress_set_step(hwnd, wParam, result);
    }
    case PBM_STEPIT:
        if (!is_progress) break;
        return control_progress_step_it(hwnd, result);
    case WM_SETFONT:
        // The ComboBox class procedure takes its new field height from the
        // font (control_combobox_geometry.cpp).
        if (class_eq(L"combobox") || class_eq(L"listbox")) break;
        return control_set_font(hwnd, wParam, result);
    case WM_GETFONT: {
        const auto* win = window_data(hwnd);
        result = win ? win->hfont : 0;
        return true;
    }
    case EM_SETLIMITTEXT:
        return control_edit_set_limit_text(hwnd, wParam, result);
    case EM_GETLIMITTEXT: {
        const auto* win = m_hwnd_mgr.find(hwnd);
        result = win ? win->edit_text_limit : 32767u;
        return true;
    }
    default:
        return false;  // Not a control message we handle
    }
    return false;
}

// PBM_GETRANGE with a PBRANGE* {int iLow; int iHigh;} (CommCtrl.h). Returns
// the low limit for wParam TRUE, the high limit for FALSE.
bool MessageSendManager::dispatch_progress_range(Marshaler& m, windowing::HWND hwnd,
                                                 u32 msg, u64 wParam, u64 lParam,
                                                 bool force_native) {
    if (msg != PBM_GETRANGE || lParam == 0) return false;
    const auto* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || (!force_native && win->wndproc != 0)) return false;
    const std::wstring_view cls = win->control_class_name();
    constexpr std::wstring_view kProgress = L"msctls_progress32";
    if (cls.size() != kProgress.size()) return false;
    for (usize i = 0; i < cls.size(); ++i) {
        if (std::towlower(static_cast<wint_t>(cls[i])) != static_cast<wint_t>(kProgress[i])) return false;
    }
    ProgressState snapshot;
    {
        std::lock_guard lock(m_control_state_mutex);
        snapshot = m_progress_state[hwnd];
    }
    (void)m.write_u32(static_cast<GuestAddr>(lParam), static_cast<u32>(snapshot.minimum));
    (void)m.write_u32(static_cast<GuestAddr>(lParam) + 4, static_cast<u32>(snapshot.maximum));
    m.set_return(static_cast<u32>(wParam != 0 ? snapshot.minimum : snapshot.maximum));
    return true;
}

} // namespace vitreo::winapi::user32
