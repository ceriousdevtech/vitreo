// SPDX-License-Identifier: LGPL-2.1-only

/// @file dialog_ui_state.cpp
/// @brief WM_CHANGEUISTATE / WM_UPDATEUISTATE / WM_QUERYUISTATE default
///        processing (keyboard cues: focus rectangles and accelerator
///        underlines).
///
/// Learn WM_CHANGEUISTATE / WM_UPDATEUISTATE / WM_QUERYUISTATE; measured by
/// tools/oracle_probe/dialog_keyboard_probe.c section U (x86 = x64):
///  * A window starts with state 0 (keyboard cues shown).
///  * WM_CHANGEUISTATE with an action other than UIS_SET / UIS_CLEAR /
///    UIS_INITIALIZE, or flags beyond UISF_HIDEFOCUS | UISF_HIDEACCEL |
///    UISF_ACTIVE, is ignored. UIS_INITIALIZE becomes UIS_CLEAR of
///    UISF_HIDEFOCUS | UISF_HIDEACCEL. A change that would leave the
///    window's own state as it is stops there; otherwise a child sends
///    WM_CHANGEUISTATE to its parent and a top-level window sends itself
///    WM_UPDATEUISTATE.
///  * WM_UPDATEUISTATE applies the change to the window, then sends
///    WM_UPDATEUISTATE to each child in z-order (each passes it on).
///  * Every one of them returns 0.

#include "winapi/user32/dialogs/dialog_ui_state.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"

namespace vitreo::winapi::inline user32 {

namespace {
/// Decode and validate wParam; false for an ignored request.
bool decode(u64 wParam, u32& action, u32& flags) {
    action = static_cast<u32>(wParam & 0xFFFF);
    flags = static_cast<u32>((wParam >> 16) & 0xFFFF);
    if ((flags & ~dlg::UISF_ALL) != 0) return false;
    if (action == dlg::UIS_INITIALIZE) {
        action = dlg::UIS_CLEAR;
        flags = dlg::UISF_HIDEFOCUS | dlg::UISF_HIDEACCEL;
    }
    return action == dlg::UIS_SET || action == dlg::UIS_CLEAR;
}
u32 apply(u32 state, u32 action, u32 flags) {
    return action == dlg::UIS_SET ? (state | flags) : (state & ~flags);
}
} // namespace

bool ui_state_message(windowing::HwndManager& hwnds, const UiStateSend& send,
                      windowing::HWND hwnd, u32 msg, u64 wParam, u64& result) {
    if (msg != dlg::WM_CHANGEUISTATE && msg != dlg::WM_UPDATEUISTATE &&
        msg != dlg::WM_QUERYUISTATE) {
        return false;
    }
    result = 0;
    windowing::WindowData* w = hwnds.find(hwnd);
    if (w == nullptr) return true;
    if (msg == dlg::WM_QUERYUISTATE) {
        result = w->ui_state;
        return true;
    }
    u32 action = 0, flags = 0;
    if (!decode(wParam, action, flags)) return true;
    const u64 normalized = (static_cast<u64>(flags) << 16) | action;
    if (msg == dlg::WM_CHANGEUISTATE) {
        if (apply(w->ui_state, action, flags) == w->ui_state) return true;
        const bool child = (w->style & dlg::WS_CHILD) != 0 && w->parent != windowing::NULL_HWND &&
                           w->parent != windowing::HWND_DESKTOP;
        if (send) {
            if (child) (void)send(w->parent, dlg::WM_CHANGEUISTATE, normalized, 0);
            else (void)send(hwnd, dlg::WM_UPDATEUISTATE, normalized, 0);
        }
        return true;
    }
    w->ui_state = apply(w->ui_state, action, flags);
    if (send) {
        for (windowing::HWND child : hwnds.enum_children(hwnd)) {
            (void)send(child, dlg::WM_UPDATEUISTATE, normalized, 0);
        }
    }
    return true;
}

} // namespace vitreo::winapi::user32
