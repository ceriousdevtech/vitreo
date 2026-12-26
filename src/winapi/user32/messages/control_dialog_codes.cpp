// SPDX-License-Identifier: LGPL-2.1-only

/// @file control_dialog_codes.cpp
/// @brief The predefined control class procedures' WM_GETDLGCODE, BM_SETSTYLE
///        and BM_SETSTATE for natively hosted controls.
///
/// Measured (tools/oracle_probe/dialog_keyboard_probe.c sections C and B,
/// tests/oracle_data/dialog_keyboard_probe{32,64}.expected, x86 = x64):
///  * WM_GETDLGCODE: see dlg::predefined_dlg_code.
///  * BM_SETSTYLE replaces only the BS_TYPEMASK bits of the style (BS_LEFT,
///    BS_FLAT, BS_CENTER and bits above the low word are ignored), leaves the
///    check state, returns 0 and leaves the last error untouched. comctl32
///    v6 keeps a split button / command link one for BS_PUSHBUTTON and
///    BS_DEFPUSHBUTTON (dlg::button_set_style_type).
///  * BM_SETSTATE: nonzero wParam sets BST_PUSHED, zero clears it; it returns
///    0. BM_GETSTATE reports BST_PUSHED and BST_FOCUS beside the check state.

#include "message_send.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"
#include "winapi/core/marshaler.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::inline user32 {

namespace {
constexpr u32 kBstPushed = 0x0004;
constexpr u32 kBstFocus = 0x0008;
constexpr u32 kBstTracking = 0x0060;
constexpr u32 kBstHot = 0x0200;
} // namespace

bool MessageSendManager::control_get_dlg_code(windowing::HWND hwnd, u64 wParam, u64 lParam,
                                              u64& result) {
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return false;
    const auto cls = dlg::predefined_class(win->control_class_name());
    u32 message = 0;
    u64 msg_wparam = wParam;
    const bool has_msg = lParam != 0 && m_dialog_msg_reader &&
                         m_dialog_msg_reader(lParam, message, msg_wparam);
    u32 code = 0;
    if (!dlg::predefined_dlg_code(cls, win->style, has_msg, message, msg_wparam, code,
                                  m_common_controls_v6)) {
        return false;
    }
    result = code;
    return true;
}

bool MessageSendManager::control_button_set_style(windowing::HWND hwnd, u64 wParam, u64 lParam,
                                                  u64& result) {
    result = 0;
    windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr) return true;
    const u32 old_type = win->style & dlg::BS_TYPEMASK;
    const u32 new_type = dlg::button_set_style_type(old_type, static_cast<u32>(wParam), m_common_controls_v6);
    win->style = (win->style & ~dlg::BS_TYPEMASK) | new_type;
    // The default push button look (and only that) follows the type; the
    // other native button kinds keep their view (a type change between
    // check box, radio and push button kinds is not re-hosted).
    const bool was_default = old_type == dlg::BS_DEFPUSHBUTTON;
    const bool is_default = new_type == dlg::BS_DEFPUSHBUTTON;
    // lParam's redraw flag needs nothing more: the native view redraws
    // itself when its look changes.
    (void)lParam;
    if (was_default != is_default) (void)m_bridge.set_push_button_default(hwnd, is_default);
    const auto kind = [](u32 type) {
        if (type <= dlg::BS_DEFPUSHBUTTON || type == 0x8 || type == 0xA) return 0;  // push
        if (type == dlg::BS_RADIOBUTTON || type == dlg::BS_AUTORADIOBUTTON) return 1;
        if (type == dlg::BS_GROUPBOX) return 2;
        return 3;
    };
    if (kind(old_type) != kind(new_type)) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED user32!BM_SETSTYLE: changing a native button "
                         "between push, radio, group box and check box kinds keeps its view "
                         "(the style is stored)\n");
        }
    }
    return true;
}

bool MessageSendManager::control_button_set_state(windowing::HWND hwnd, u64 wParam, u64& result) {
    result = 0;
    const bool pushed = wParam != 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (pushed) m_button_pushed.insert(hwnd);
        else m_button_pushed.erase(hwnd);
    }
    (void)m_bridge.set_button_highlight(hwnd, pushed);
    return true;
}

u32 MessageSendManager::button_state_flags(windowing::HWND hwnd) const {
    u32 flags = 0;
    {
        std::lock_guard lock(m_control_state_mutex);
        if (m_button_pushed.count(hwnd) != 0) flags |= kBstPushed;
        // BST_FOCUS follows the class procedure's WM_SETFOCUS / WM_KILLFOCUS
        // (radio_focus_probe: set by a bare WM_SETFOCUS too).
        if (m_button_focused.count(hwnd) != 0) flags |= kBstFocus;
        // A click in progress (WM_LBUTTONDOWN until WM_LBUTTONUP): two state
        // bits Learn does not name, measured 0x0060 (radio_focus_probe "down":
        // st=006c pushed, "moved": st=0068 after leaving the button).
        if (m_button_tracking.count(hwnd) != 0) flags |= kBstTracking;
        if (m_button_hot.count(hwnd) != 0) flags |= kBstHot;
    }
    return flags;
}

bool MessageSendManager::dispatch_dialog_keys(Marshaler& m, windowing::HWND hwnd, u32 msg,
                                              u64 wParam, u64 lParam, bool force_native) {
    constexpr u32 kWmKeyDown = 0x0100, kWmKeyUp = 0x0101, kWmChar = 0x0102, kWmClose = 0x0010;
    constexpr u32 kVkSpace = 0x20;
    if (msg != kWmKeyDown && msg != kWmKeyUp && msg != kWmChar) return false;
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || (!force_native && win->wndproc != 0)) return false;
    const auto cls = dlg::predefined_class(win->control_class_name());
    const auto key_down = [this](u32 vk) { return m_key_state && (m_key_state(vk) & 0x8000) != 0; };
    const windowing::HWND parent = win->parent;
    const windowing::WindowData* parent_win = m_hwnd_mgr.find(parent);
    const bool in_dialog = (win->style & dlg::WS_CHILD) != 0 && parent_win != nullptr &&
                           parent_win->is_dialog;

    if (cls == dlg::PredefinedClass::Edit && (win->style & dlg::ES_MULTILINE) != 0) {
        if (msg == kWmKeyDown && wParam == dlg::VK_TAB) {
            if (in_dialog && !key_down(dlg::VK_CONTROL)) {
                (void)send_message(parent, dlg::WM_NEXTDLGCTL, key_down(dlg::VK_SHIFT) ? 1 : 0, 0);
            } else if (key_down(dlg::VK_CONTROL)) {
                (void)edit_insert_typed_text(m, hwnd, u"\t");
            }
            m.set_return(0u);
            return true;
        }
        if (msg == kWmKeyDown && wParam == dlg::VK_RETURN && in_dialog &&
            (win->style & dlg::ES_WANTRETURN) == 0) {
            const u64 def = send_message(parent, dlg::DM_GETDEFID, 0, 0);
            if (((def >> 16) & 0xFFFF) == dlg::DC_HASDEFID) {
                windowing::HWND button = windowing::NULL_HWND;
                for (windowing::HWND child : m_hwnd_mgr.enum_children(parent)) {
                    const windowing::WindowData* c = m_hwnd_mgr.find(child);
                    if (c != nullptr && (c->ctrl_id & 0xFFFF) == (def & 0xFFFF)) { button = child; break; }
                }
                if (button != windowing::NULL_HWND) {
                    (void)send_message(parent, dlg::WM_NEXTDLGCTL, static_cast<u64>(button), 1);
                    (void)post_message(button, kWmKeyDown, dlg::VK_RETURN, lParam);
                }
            }
            m.set_return(0u);
            return true;
        }
        if (msg == kWmKeyDown && wParam == dlg::VK_ESCAPE && in_dialog) {
            (void)post_message(parent, kWmClose, 0, 0);
            m.set_return(0u);
            return true;
        }
        if (msg == kWmChar && (wParam & 0xFFFF) == '\r') {
            if ((win->style & dlg::ES_WANTRETURN) != 0 || !in_dialog) {
                (void)edit_insert_typed_text(m, hwnd, u"\r\n");
            }
            m.set_return(0u);
            return true;
        }
        if (msg == kWmChar && (wParam & 0xFFFF) == '\t') {
            if (!in_dialog) (void)edit_insert_typed_text(m, hwnd, u"\t");
            m.set_return(0u);
            return true;
        }
        if (msg == kWmChar && (wParam & 0xFFFF) == 0x1B) {
            m.set_return(0u);
            return true;
        }
        return false;
    }

    if (cls == dlg::PredefinedClass::Button && wParam == kVkSpace &&
        (msg == kWmKeyDown || msg == kWmKeyUp)) {
        const u32 type = win->style & dlg::BS_TYPEMASK;
        if (type == dlg::BS_GROUPBOX) return false;
        u64 ignored = 0;
        if (msg == kWmKeyDown) {
            (void)control_button_set_state(hwnd, 1, ignored);
        } else {
            bool pushed = false;
            {
                std::lock_guard lock(m_control_state_mutex);
                pushed = m_button_pushed.count(hwnd) != 0;
            }
            if (pushed) {
                (void)control_button_set_state(hwnd, 0, ignored);
                m_bridge.apply_auto_button_click(hwnd);
                if (in_dialog || (parent != windowing::NULL_HWND && parent != windowing::HWND_DESKTOP)) {
                    (void)send_message(parent, windowing::WM::COMMAND, win->ctrl_id & 0xFFFFu,
                                       static_cast<u64>(hwnd));
                }
            }
        }
        m.set_return(0u);
        return true;
    }
    return false;
}

} // namespace vitreo::winapi::user32
