// SPDX-License-Identifier: LGPL-2.1-only

/// @file dialog_keyboard.cpp
/// @brief The dialog box keyboard interface: IsDialogMessage,
///        GetNextDlgTabItem, GetNextDlgGroupItem, WM_NEXTDLGCTL, the dialog
///        manager's focus change and default push button.
///
/// Contract: Learn "Dialog Box Programming Considerations" (Dialog Box
/// Keyboard Interface, WS_TABSTOP, WS_GROUP, Mnemonics, Dialog Box Default
/// Message Processing), IsDialogMessage, GetNextDlgTabItem,
/// GetNextDlgGroupItem, WM_GETDLGCODE, WM_NEXTDLGCTL, DM_GETDEFID. What Learn
/// leaves open is measured by tools/oracle_probe/dialog_keyboard_probe.c
/// (tests/oracle_data/dialog_keyboard_probe{32,64}.expected, x86 = x64):
///  * Controls are walked in creation order; a visible, enabled child with
///    WS_EX_CONTROLPARENT is replaced by its own controls (recursively). A
///    container passed as hCtl stands after its last control.
///  * Eligibility reads the WS_VISIBLE / WS_DISABLED style bits, not whether
///    the dialog itself is shown (N hidden_*).
///  * hCtl NULL, the dialog itself or a window outside it: forward gives the
///    first tab stop (the first control when there is none, N notab_null) or
///    for groups the first control; backward gives NULL. With no other
///    eligible control the result is hCtl.
///  * IsDialogMessage: messages for windows outside the dialog return FALSE;
///    every other message is consumed (TRUE). Keys a control asks for (its
///    WM_GETDLGCODE with the MSG) and all other messages are translated and
///    dispatched. ENTER/VK_EXECUTE send WM_COMMAND(the focus's id when it is
///    the default push button (DLGC_DEFPUSHBUTTON), else DM_GETDEFID's id or
///    IDOK, BN_CLICKED, that control or NULL) unless that control is disabled
///    (button_cmdlink_keys_probe [enter], also outside a dialog); ESC
///    sends IDCANCEL the same way. Arrow keys move in the group and click an
///    unchecked automatic radio button (BM_CLICK); Tab (Ctrl+Tab alike) into
///    a radio group lands on its checked radio button. Mnemonics (WM_SYSCHAR, or
///    WM_CHAR for a control without DLGC_WANTCHARS) search from the control
///    after the focus, wrapping, skipping disabled controls and SS_NOPREFIX
///    statics (hidden ones are not skipped): a static or group box moves the
///    focus to the next tab stop after it; a push button flashes (BM_SETSTATE
///    TRUE/FALSE) and sends its parent WM_COMMAND without taking the focus;
///    another button takes the focus and, unless another control shares the
///    mnemonic, gets BM_CLICK; any other control takes the focus.
///  * The dialog manager's focus changes (not plain SetFocus) move the
///    default push button: a push button that gets the focus becomes
///    BS_DEFPUSHBUTTON and every other one BS_PUSHBUTTON; any other control
///    gives the default back to DM_GETDEFID's control (X handle*).

#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"
#include "winapi/user32/dialogs/dialog_internal.hpp"
#include "winapi/user32/messages/ansi_char_message.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <optional>
#include <cwctype>
#include <vector>

namespace vitreo::winapi::inline user32 {

namespace {
using windowing::HWND;
using windowing::NULL_HWND;

constexpr u32 kWmKeyDown = 0x0100;
constexpr u32 kWmChar = 0x0102;
constexpr u32 kWmSysChar = 0x0106;
constexpr u32 kWmKeyFirst = 0x0100;
constexpr u32 kWmKeyLast = 0x0109;
constexpr u64 kMaxLong = 0x7FFFFFFF;

[[nodiscard]] bool style_visible(const windowing::WindowData& w) noexcept {
    return (w.style & dlg::WS_VISIBLE) != 0;
}
[[nodiscard]] bool style_enabled(const windowing::WindowData& w) noexcept {
    return w.enabled && (w.style & dlg::WS_DISABLED) == 0;
}

/// The mnemonic character of a control text ('&' prefix; "&&" is a literal
/// ampersand), upper-cased; 0 without one.
[[nodiscard]] u32 mnemonic_of(const std::wstring& text) {
    for (usize i = 0; i + 1 < text.size(); ++i) {
        if (text[i] != L'&') continue;
        if (text[i + 1] == L'&') { ++i; continue; }
        return static_cast<u32>(std::towupper(static_cast<wint_t>(text[i + 1])));
    }
    return 0;
}
} // namespace

// ---- control walk -------------------------------------------------------

void DialogManager::flatten_controls(HWND parent, std::vector<HWND>& out) const {
    for (HWND child : m_hwnd_mgr.enum_children(parent)) {
        const windowing::WindowData* w = m_hwnd_mgr.find(child);
        if (w == nullptr) continue;
        if ((w->ex_style & dlg::WS_EX_CONTROLPARENT) != 0 && style_visible(*w) &&
            style_enabled(*w)) {
            flatten_controls(child, out);
            continue;
        }
        out.push_back(child);
    }
}

bool DialogManager::is_descendant(HWND dlg, HWND hwnd) const {
    for (u32 depth = 0; depth < 64 && hwnd != NULL_HWND && hwnd != windowing::HWND_DESKTOP;
         ++depth) {
        const windowing::WindowData* w = m_hwnd_mgr.find(hwnd);
        if (w == nullptr || (w->style & dlg::WS_CHILD) == 0) return false;
        if (w->parent == dlg) return true;
        hwnd = w->parent;
    }
    return false;
}

HWND DialogManager::direct_dlg_item(HWND dlg, u32 id) const {
    for (HWND child : m_hwnd_mgr.enum_children(dlg)) {
        const windowing::WindowData* w = m_hwnd_mgr.find(child);
        if (w != nullptr && (w->ctrl_id & 0xFFFF) == (id & 0xFFFF)) return child;
    }
    return NULL_HWND;
}

namespace {
/// Where hCtl stands in the walk: an index into the list, or (container)
/// just after the given index. -1 when hCtl is not in the dialog.
struct WalkPos {
    i64 index = -1;
    bool after = false;  // a container: stands after `index`
};

WalkPos locate(const std::vector<HWND>& list, HWND dlg, HWND ctl,
               const windowing::HwndManager& hwnds) {
    WalkPos pos;
    if (ctl == NULL_HWND || ctl == dlg) return pos;
    if (auto it = std::find(list.begin(), list.end(), ctl); it != list.end()) {
        pos.index = it - list.begin();
        return pos;
    }
    // A descendant of a listed control (inside a non-CONTROLPARENT child)
    // stands for that control; an expanded container stands after its last
    // listed descendant.
    HWND cur = ctl;
    for (u32 depth = 0; depth < 64; ++depth) {
        const windowing::WindowData* w = hwnds.find(cur);
        if (w == nullptr || (w->style & 0x40000000u) == 0) break;
        const HWND parent = w->parent;
        if (parent == dlg || parent == NULL_HWND) break;
        if (auto it = std::find(list.begin(), list.end(), parent); it != list.end()) {
            pos.index = it - list.begin();
            return pos;
        }
        cur = parent;
    }
    i64 last = -1;
    for (usize i = 0; i < list.size(); ++i) {
        HWND h = list[i];
        for (u32 depth = 0; depth < 64 && h != NULL_HWND && h != dlg; ++depth) {
            if (h == ctl) { last = static_cast<i64>(i); break; }
            const windowing::WindowData* w = hwnds.find(h);
            if (w == nullptr) break;
            h = w->parent;
        }
    }
    if (last >= 0) {
        pos.index = last;
        pos.after = true;
    }
    return pos;
}
} // namespace

HWND DialogManager::next_tab_item(HWND dlg, HWND ctl, bool previous) {
    if (dlg == NULL_HWND || !m_hwnd_mgr.is_valid(dlg)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        return NULL_HWND;
    }
    std::vector<HWND> list;
    flatten_controls(dlg, list);
    const auto eligible = [&](HWND h) {
        const windowing::WindowData* w = m_hwnd_mgr.find(h);
        return w != nullptr && (w->style & dlg::WS_TABSTOP) != 0 && style_visible(*w) &&
               style_enabled(*w);
    };
    const WalkPos pos = locate(list, dlg, ctl, m_hwnd_mgr);
    const i64 n = static_cast<i64>(list.size());
    if (n == 0) return pos.index >= 0 ? ctl : NULL_HWND;
    if (pos.index < 0) {
        if (previous) return NULL_HWND;
        for (HWND h : list) if (eligible(h)) return h;
        return list.front();
    }
    // Scan the other positions cyclically.
    for (i64 step = 1; step <= n; ++step) {
        i64 i = 0;
        if (previous) {
            i = pos.after ? pos.index - (step - 1) : pos.index - step;
        } else {
            i = pos.index + step;
        }
        i = ((i % n) + n) % n;
        if (!pos.after && i == pos.index) break;
        if (eligible(list[static_cast<usize>(i)])) return list[static_cast<usize>(i)];
    }
    return ctl;
}

HWND DialogManager::next_group_item(HWND dlg, HWND ctl, bool previous) {
    if (dlg == NULL_HWND || !m_hwnd_mgr.is_valid(dlg)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        return NULL_HWND;
    }
    std::vector<HWND> list;
    flatten_controls(dlg, list);
    const i64 n = static_cast<i64>(list.size());
    const auto eligible = [&](HWND h) {
        const windowing::WindowData* w = m_hwnd_mgr.find(h);
        return w != nullptr && style_visible(*w) && style_enabled(*w);
    };
    const auto group_start = [&](i64 i) {
        const windowing::WindowData* w = m_hwnd_mgr.find(list[static_cast<usize>(i)]);
        return i == 0 || (w != nullptr && (w->style & dlg::WS_GROUP) != 0);
    };
    const WalkPos pos = locate(list, dlg, ctl, m_hwnd_mgr);
    if (n == 0) return pos.index >= 0 ? ctl : NULL_HWND;
    if (pos.index < 0) {
        if (previous) return NULL_HWND;
        for (HWND h : list) if (eligible(h)) return h;
        return list.front();
    }
    // The group holding the position: [first, last].
    i64 first = pos.index;
    while (!group_start(first)) --first;
    i64 last = pos.index;
    while (last + 1 < n && !group_start(last + 1)) ++last;
    const i64 size = last - first + 1;
    for (i64 step = 1; step <= size; ++step) {
        i64 off = pos.index - first;
        if (previous) off = pos.after ? off - (step - 1) : off - step;
        else off += step;
        off = ((off % size) + size) % size;
        const i64 i = first + off;
        if (!pos.after && i == pos.index) break;
        if (eligible(list[static_cast<usize>(i)])) return list[static_cast<usize>(i)];
    }
    return ctl;
}

// ---- focus and the default push button ---------------------------------

u32 DialogManager::dlg_code(HWND ctl, u64 vk, GuestAddr guest_msg) {
    return static_cast<u32>(send(ctl, dlg::WM_GETDLGCODE, vk, guest_msg));
}

void DialogManager::update_default_button(HWND dlg, HWND new_focus) {
    std::vector<HWND> list;
    flatten_controls(dlg, list);
    const u32 new_code = new_focus != NULL_HWND ? dlg_code(new_focus, 0, 0) : 0;
    const bool new_is_push =
        (new_code & (dlg::DLGC_DEFPUSHBUTTON | dlg::DLGC_UNDEFPUSHBUTTON)) != 0;
    HWND def_ctl = new_focus;
    if (!new_is_push) {
        const u64 id = send(dlg, dlg::DM_GETDEFID, 0, 0);
        def_ctl = ((id >> 16) & 0xFFFF) == dlg::DC_HASDEFID
                      ? direct_dlg_item(dlg, static_cast<u32>(id & 0xFFFF))
                      : NULL_HWND;
    }
    for (HWND h : list) {
        if (h == def_ctl) continue;
        if ((dlg_code(h, 0, 0) & dlg::DLGC_DEFPUSHBUTTON) != 0) {
            (void)send(h, dlg::BM_SETSTYLE, dlg::BS_PUSHBUTTON, 1);
        }
    }
    if (def_ctl != NULL_HWND && (dlg_code(def_ctl, 0, 0) & dlg::DLGC_UNDEFPUSHBUTTON) != 0) {
        (void)send(def_ctl, dlg::BM_SETSTYLE, dlg::BS_DEFPUSHBUTTON, 1);
    }
}

void DialogManager::dlg_set_focus(HWND dlg, HWND ctl) {
    if (ctl == NULL_HWND || m_user32_ext_mgr == nullptr) return;
    if ((dlg_code(ctl, 0, 0) & dlg::DLGC_HASSETSEL) != 0) {
        (void)send(ctl, dlg::EM_SETSEL, 0, kMaxLong);
    }
    (void)m_user32_ext_mgr->set_keyboard_focus(ctl, true);
    update_default_button(dlg, ctl);
}

void DialogManager::focus_first_control(HWND dlg) {
    const HWND first = next_tab_item(dlg, NULL_HWND, false);
    if (first != NULL_HWND) {
        dlg_set_focus(dlg, first);
    } else if (m_user32_ext_mgr != nullptr && m_user32_ext_mgr->keyboard_focus_window() != dlg) {
        // No control: the dialog keeps the focus itself (I v3_true: focus=D).
        (void)m_user32_ext_mgr->set_keyboard_focus(dlg, true);
    }
}

void DialogManager::focus_dialog_on_setfocus(HWND dlg) {
    if (m_user32_ext_mgr == nullptr) return;
    if (m_user32_ext_mgr->keyboard_focus_window() != dlg) return;
    focus_first_control(dlg);
}

HWND DialogManager::initial_focus_control(HWND dlg) {
    const windowing::WindowData* w = m_hwnd_mgr.find(dlg);
    if (w == nullptr || (w->style & dlg::WS_CHILD) != 0) return NULL_HWND;
    return next_tab_item(dlg, NULL_HWND, false);
}

u64 DialogManager::next_dlg_ctl(HWND dlg, u64 wParam, u64 lParam) {
    if (m_user32_ext_mgr == nullptr) return 1;
    const HWND focus = m_user32_ext_mgr->keyboard_focus_window();
    if ((lParam & 0xFFFF) != 0) {
        const auto target = static_cast<HWND>(wParam);
        const windowing::WindowData* w = m_hwnd_mgr.find(target);
        if (w == nullptr) return 1;
        // X handle_disabled: a disabled control does not take the focus, but
        // the default push button still follows it.
        if (!style_enabled(*w)) {
            update_default_button(dlg, target);
            return 1;
        }
        dlg_set_focus(dlg, target);
        return 1;
    }
    // Learn: ignored while the focus is not on a control of the dialog.
    if (focus != dlg && !is_descendant(dlg, focus)) return 1;
    const HWND next = next_tab_item(dlg, focus == dlg ? NULL_HWND : focus, wParam != 0);
    if (next != NULL_HWND) dlg_set_focus(dlg, next);
    return 1;
}

void DialogManager::clear_ui_cue(HWND dlg, u32 flag) {
    const windowing::WindowData* w = m_hwnd_mgr.find(dlg);
    if (w == nullptr || (w->ui_state & flag) == 0) return;
    (void)send(dlg, dlg::WM_CHANGEUISTATE, (static_cast<u64>(flag) << 16) | dlg::UIS_CLEAR, 0);
}

// ---- IsDialogMessage ------------------------------------------------------

void DialogManager::dispatch_from_dialog(const windowing::MSG& msg, bool ansi) {
    if (m_msgloop_mgr == nullptr) return;
    windowing::MSG m = msg;
    if (ansi && ansi_char_message::is_char_message(m.message) &&
        m_msgloop_mgr->window_is_unicode(m.hwnd)) {
        m.wParam = ansi_char_message::to_unicode(m.wParam);
    }
    (void)m_msgloop_mgr->translate_message(msg);
    (void)m_msgloop_mgr->dispatch_message(m);
}

namespace {
/// Learn "The WS_GROUP Style": the system moves WS_TABSTOP to the radio
/// button the user selects in a group (R before_radio: after the mnemonic's
/// BM_CLICK on 109 it has WS_TABSTOP and 108 lost it).
void move_radio_tabstop(windowing::HwndManager& hwnds, const std::vector<HWND>& group, HWND radio) {
    for (HWND h : group) {
        windowing::WindowData* w = hwnds.find(h);
        if (w == nullptr) continue;
        const u32 type = w->style & dlg::BS_TYPEMASK;
        if (dlg::predefined_class(w->control_class_name()) != dlg::PredefinedClass::Button ||
            (type != dlg::BS_RADIOBUTTON && type != dlg::BS_AUTORADIOBUTTON)) {
            continue;
        }
        if (h == radio) w->style |= dlg::WS_TABSTOP;
        else w->style &= ~dlg::WS_TABSTOP;
    }
}
} // namespace

void DialogManager::click_auto_radio(HWND dlg, HWND radio) {
    // BM_CLICK on an enabled automatic radio button checks it.
    (void)send(radio, dlg::BM_CLICK, 1, 0);
    const windowing::WindowData* w = m_hwnd_mgr.find(radio);
    if (w == nullptr || !style_enabled(*w)) return;
    std::vector<HWND> group{radio};
    HWND probe = radio;
    for (u32 guard = 0; guard < 256; ++guard) {
        probe = next_group_item(dlg, probe, false);
        if (probe == NULL_HWND || probe == radio) break;
        group.push_back(probe);
    }
    move_radio_tabstop(m_hwnd_mgr, group, radio);
}

bool DialogManager::handle_mnemonic(HWND dlg, HWND from, u32 ch) {
    const u32 want = static_cast<u32>(std::towupper(static_cast<wint_t>(ch)));
    if (want == 0) return false;
    std::vector<HWND> list;
    flatten_controls(dlg, list);
    if (list.empty()) return false;
    i64 start = -1;
    if (auto it = std::find(list.begin(), list.end(), from); it != list.end()) {
        start = it - list.begin();
    }
    const i64 n = static_cast<i64>(list.size());
    const auto matches = [&](HWND h, u32& code) {
        const windowing::WindowData* w = m_hwnd_mgr.find(h);
        if (w == nullptr) return false;
        code = dlg_code(h, 0, 0);
        if (!style_enabled(*w)) return false;
        if ((code & dlg::DLGC_STATIC) != 0 &&
            dlg::predefined_class(w->control_class_name()) == dlg::PredefinedClass::Static &&
            (w->style & dlg::SS_NOPREFIX) != 0) {
            return false;
        }
        // The Win32 window text (with its '&'); a native label shows it
        // without the prefix.
        const bool edit = dlg::predefined_class(w->control_class_name()) == dlg::PredefinedClass::Edit;
        return mnemonic_of(edit ? get_window_text(h) : w->title) == want;
    };
    for (i64 step = 1; step <= n; ++step) {
        const i64 i = ((start + step) % n + n) % n;
        const HWND h = list[static_cast<usize>(i)];
        u32 code = 0;
        if (!matches(h, code)) continue;
        if ((code & dlg::DLGC_STATIC) != 0) {
            const HWND next = next_tab_item(dlg, h, false);
            if (next != NULL_HWND && next != h) dlg_set_focus(dlg, next);
            return true;
        }
        if ((code & (dlg::DLGC_DEFPUSHBUTTON | dlg::DLGC_UNDEFPUSHBUTTON)) != 0) {
            (void)send(h, dlg::BM_SETSTATE, 1, 0);
            (void)send(h, dlg::BM_SETSTATE, 0, 0);
            const windowing::WindowData* w = m_hwnd_mgr.find(h);
            if (w != nullptr && w->parent != NULL_HWND) {
                (void)send(w->parent, windowing::WM::COMMAND,
                           (static_cast<u64>(dlg::BN_CLICKED) << 16) | (w->ctrl_id & 0xFFFF),
                           static_cast<u64>(h));
            }
            return true;
        }
        dlg_set_focus(dlg, h);
        if ((code & dlg::DLGC_BUTTON) != 0) {
            bool shared = false;
            for (i64 more = step + 1; more <= n && !shared; ++more) {
                const HWND other = list[static_cast<usize>(((start + more) % n + n) % n)];
                u32 other_code = 0;
                shared = other != h && matches(other, other_code);
            }
            const windowing::WindowData* w = m_hwnd_mgr.find(h);
            const bool radio = (code & dlg::DLGC_RADIOBUTTON) != 0;
            const bool checked_radio = radio && send(h, dlg::BM_GETCHECK, 0, 0) != 0;
            if (!shared && w != nullptr && !checked_radio) {
                if (radio && (w->style & dlg::BS_TYPEMASK) == dlg::BS_AUTORADIOBUTTON) click_auto_radio(dlg, h);
                else (void)send(h, dlg::BM_CLICK, 1, 0);
            }
        }
        return true;
    }
    return false;
}

bool DialogManager::modal_keyboard_message(HWND dlg, const windowing::MSG& msg) {
    if (msg.message < kWmKeyFirst || msg.message > kWmKeyLast) return false;
    if (msg.hwnd != dlg && !is_descendant(dlg, msg.hwnd)) return false;
    // WM_GETDLGCODE's lParam is a guest MSG: this thread's USER scratch.
    GuestAddr p = 0;
    std::optional<ThreadScratch::Frame> frame;
    if (m_user32_ext_mgr != nullptr) {
        frame.emplace(m_user32_ext_mgr->thread_scratch().reserve(48));
        p = frame->address();
    }
    if (p != 0) {
        if (m_guest_64bit) {
            (void)m_memory.write_u64(p, static_cast<u64>(msg.hwnd));
            (void)m_memory.write_u32(p + 8, msg.message);
            (void)m_memory.write_u32(p + 12, 0);
            (void)m_memory.write_u64(p + 16, msg.wParam);
            (void)m_memory.write_u64(p + 24, msg.lParam);
            (void)m_memory.write_u32(p + 32, msg.time);
            (void)m_memory.write_u32(p + 36, static_cast<u32>(msg.pt.x));
            (void)m_memory.write_u32(p + 40, static_cast<u32>(msg.pt.y));
            (void)m_memory.write_u32(p + 44, 0);
        } else {
            (void)m_memory.write_u32(p, static_cast<u32>(msg.hwnd));
            (void)m_memory.write_u32(p + 4, msg.message);
            (void)m_memory.write_u32(p + 8, static_cast<u32>(msg.wParam));
            (void)m_memory.write_u32(p + 12, static_cast<u32>(msg.lParam));
            (void)m_memory.write_u32(p + 16, msg.time);
            (void)m_memory.write_u32(p + 20, static_cast<u32>(msg.pt.x));
            (void)m_memory.write_u32(p + 24, static_cast<u32>(msg.pt.y));
        }
    }
    return is_dialog_message(dlg, msg, p, /*ansi=*/false, /*call_filter=*/false);
}

bool DialogManager::is_dialog_message(HWND dlg, const windowing::MSG& in, GuestAddr guest_msg,
                                      bool ansi, bool call_filter) {
    if (dlg == NULL_HWND || !m_hwnd_mgr.is_valid(dlg)) return false;
    if (in.hwnd == NULL_HWND || (in.hwnd != dlg && !is_descendant(dlg, in.hwnd))) return false;
    // A DS_CONTROL dialog is a page inside its parent dialog (Learn DS_CONTROL:
    // "works well as a child window of another dialog box, much like a page in
    // a property sheet ... allows the user to tab among the control windows of
    // a child dialog box, use its accelerator keys"): the keyboard interface
    // (Tab order, ENTER's default push button, ESC's IDCANCEL, mnemonics) is
    // the outermost dialog's. A wizard that pumps IsDialogMessage(page) first
    // still gets ENTER on its Next button.
    for (u32 depth = 0; depth < 64; ++depth) {
        const windowing::WindowData* w = m_hwnd_mgr.find(dlg);
        if (w == nullptr || !w->is_dialog || (w->style & dlg::WS_CHILD) == 0 ||
            (w->style & dlg::DS_CONTROL) == 0) {
            break;
        }
        const windowing::WindowData* parent = m_hwnd_mgr.find(w->parent);
        if (parent == nullptr || !parent->is_dialog) break;
        dlg = w->parent;
    }
    windowing::MSG msg = in;
    // Learn MessageProc: dialog boxes hand their messages to WH_MSGFILTER
    // with MSGF_DIALOGBOX; a nonzero return consumes the message.
    constexpr i32 MSGF_DIALOGBOX = 0;
    if (call_filter && m_user32_ext_mgr != nullptr &&
        m_user32_ext_mgr->call_msg_filter(msg, MSGF_DIALOGBOX)) {
        return true;
    }
    const auto key_down = [&](u32 vk) {
        return m_user32_ext_mgr != nullptr && (m_user32_ext_mgr->thread_key_state(vk) & 0x8000) != 0;
    };
    switch (msg.message) {
    case kWmKeyDown: {
        const u32 vk = static_cast<u32>(msg.wParam);
        const u32 code = dlg_code(msg.hwnd, vk, guest_msg);
        if ((code & (dlg::DLGC_WANTALLKEYS | dlg::DLGC_WANTMESSAGE)) != 0) break;
        switch (vk) {
        case dlg::VK_TAB: {
            if ((code & dlg::DLGC_WANTTAB) != 0) break;
            const HWND from = msg.hwnd == dlg ? NULL_HWND : msg.hwnd;
            const bool back = key_down(dlg::VK_SHIFT);
            // K ctrltab_singleline: Tab into a radio group lands on the
            // group's checked radio button; leaving the group backwards from
            // inside it goes past the group's tab stop (ctrlshifttab).
            // Ctrl+Tab is Tab here.
            const auto land = [&](HWND cand) {
                if (cand == NULL_HWND || (dlg_code(cand, 0, 0) & dlg::DLGC_RADIOBUTTON) == 0 ||
                    send(cand, dlg::BM_GETCHECK, 0, 0) != 0) {
                    return cand;
                }
                HWND probe = cand;
                for (u32 guard = 0; guard < 256; ++guard) {
                    probe = next_group_item(dlg, probe, false);
                    if (probe == NULL_HWND || probe == cand) break;
                    if ((dlg_code(probe, 0, 0) & dlg::DLGC_RADIOBUTTON) != 0 &&
                        send(probe, dlg::BM_GETCHECK, 0, 0) != 0) {
                        return probe;
                    }
                }
                return cand;
            };
            HWND cand = next_tab_item(dlg, from, back);
            HWND next = land(cand);
            if (next == msg.hwnd && cand != msg.hwnd && cand != NULL_HWND) {
                next = land(next_tab_item(dlg, cand, back));
            }
            clear_ui_cue(dlg, dlg::UISF_HIDEFOCUS);
            if (next != NULL_HWND && next != msg.hwnd) dlg_set_focus(dlg, next);
            return true;
        }
        case dlg::VK_LEFT: case dlg::VK_UP: case dlg::VK_RIGHT: case dlg::VK_DOWN: {
            if ((code & dlg::DLGC_WANTARROWS) != 0) break;
            const bool back = vk == dlg::VK_LEFT || vk == dlg::VK_UP;
            const HWND next = next_group_item(dlg, msg.hwnd == dlg ? NULL_HWND : msg.hwnd, back);
            clear_ui_cue(dlg, dlg::UISF_HIDEFOCUS);
            if (next == NULL_HWND || next == msg.hwnd) return true;
            const u32 next_code = dlg_code(next, 0, 0);
            if ((next_code & dlg::DLGC_STATIC) != 0) return true;
            dlg_set_focus(dlg, next);
            const windowing::WindowData* w = m_hwnd_mgr.find(next);
            if ((next_code & dlg::DLGC_RADIOBUTTON) != 0 && w != nullptr &&
                (w->style & dlg::BS_TYPEMASK) == dlg::BS_AUTORADIOBUTTON &&
                send(next, dlg::BM_GETCHECK, 0, 0) == 0) {
                click_auto_radio(dlg, next);
            }
            return true;
        }
        case dlg::VK_RETURN: case dlg::VK_EXECUTE: {
            // button_cmdlink_keys_probe [enter] / [dlgenter] (x86 = x64): the
            // focus is asked again (WM_GETDLGCODE without a MSG); when it is
            // the default push button (DLGC_DEFPUSHBUTTON: a push button, split
            // button or command link the dialog manager's focus change made
            // default) ENTER is its WM_COMMAND, without DM_GETDEFID. A window
            // that is not a dialog answers DM_GETDEFID 0 (DefWindowProc), so
            // there ENTER is IDOK with no control behind it.
            if (msg.hwnd != dlg && (dlg_code(msg.hwnd, 0, 0) & dlg::DLGC_DEFPUSHBUTTON) != 0) {
                const windowing::WindowData* fw = m_hwnd_mgr.find(msg.hwnd);
                if (fw != nullptr) {
                    (void)send(dlg, windowing::WM::COMMAND,
                               (static_cast<u64>(dlg::BN_CLICKED) << 16) | (fw->ctrl_id & 0xFFFF),
                               static_cast<u64>(msg.hwnd));
                }
                return true;
            }
            const u64 def = send(dlg, dlg::DM_GETDEFID, 0, 0);
            const u32 id = ((def >> 16) & 0xFFFF) == dlg::DC_HASDEFID
                               ? static_cast<u32>(def & 0xFFFF) : dlg::IDOK;
            const HWND ctl = direct_dlg_item(dlg, id);
            const windowing::WindowData* w = m_hwnd_mgr.find(ctl);
            if (w == nullptr || style_enabled(*w)) {
                (void)send(dlg, windowing::WM::COMMAND, (static_cast<u64>(dlg::BN_CLICKED) << 16) | id,
                           static_cast<u64>(ctl));
            }
            return true;
        }
        case dlg::VK_ESCAPE: {
            const HWND ctl = direct_dlg_item(dlg, dlg::IDCANCEL);
            const windowing::WindowData* w = m_hwnd_mgr.find(ctl);
            if (w == nullptr || style_enabled(*w)) {
                (void)send(dlg, windowing::WM::COMMAND,
                           (static_cast<u64>(dlg::BN_CLICKED) << 16) | dlg::IDCANCEL,
                           static_cast<u64>(ctl));
            }
            return true;
        }
        default:
            break;
        }
        break;
    }
    case kWmChar:
    case kWmSysChar: {
        const u32 code = dlg_code(msg.hwnd, msg.wParam, guest_msg);
        // A WM_SYSCHAR mnemonic is the dialog's whatever the focus answers:
        // button_cmdlink_keys_probe [dlgedit] alt_y_in_edit asks the
        // multiline edit (0x8D, DLGC_WANTALLKEYS = DLGC_WANTMESSAGE) and
        // still presses &Yes. WM_CHAR stays the control's when it wants it.
        const u32 wants = msg.message == kWmChar
                              ? (dlg::DLGC_WANTCHARS | dlg::DLGC_WANTALLKEYS | dlg::DLGC_WANTMESSAGE)
                              : 0u;
        if ((code & wants) != 0) break;
        u64 ch = msg.wParam;
        if (ansi) ch = ansi_char_message::to_unicode(ch);
        // A control character (the CHAR of a Tab or Enter) is not a mnemonic.
        if ((ch & 0xFFFF) < 0x20) return true;
        if (msg.message == kWmSysChar) clear_ui_cue(dlg, dlg::UISF_HIDEACCEL);
        (void)handle_mnemonic(dlg, msg.hwnd, static_cast<u32>(ch & 0xFFFF));
        return true;
    }
    default:
        break;
    }
    dispatch_from_dialog(msg, ansi);
    return true;
}

// ---- thunks -----------------------------------------------------------------

namespace {
windowing::MSG read_guest_msg(Marshaler& m, GuestAddr p) {
    windowing::MSG msg{};
    const bool wide = m.cpu_is_64bit();
    auto& mem = m.memory();
    if (wide) {
        msg.hwnd = static_cast<HWND>(mem.read_u64(p).value_or(0));
        msg.message = mem.read_u32(p + 8).value_or(0);
        msg.wParam = mem.read_u64(p + 16).value_or(0);
        msg.lParam = mem.read_u64(p + 24).value_or(0);
        msg.time = mem.read_u32(p + 32).value_or(0);
    } else {
        msg.hwnd = static_cast<HWND>(mem.read_u32(p).value_or(0));
        msg.message = mem.read_u32(p + 4).value_or(0);
        msg.wParam = mem.read_u32(p + 8).value_or(0);
        msg.lParam = mem.read_u32(p + 12).value_or(0);
        msg.time = mem.read_u32(p + 16).value_or(0);
    }
    return msg;
}

void is_dialog_message_thunk(Marshaler& m, DialogManager& mgr, bool ansi) {
    const auto dlg = static_cast<HWND>(m.arg(0));
    const GuestAddr p = m.arg_ptr(1);
    if (p == 0) { m.set_return(0u); return; }
    mgr.set_guest_64bit(m.cpu_is_64bit());
    const windowing::MSG msg = read_guest_msg(m, p);
    m.set_return(mgr.is_dialog_message(dlg, msg, p, ansi) ? 1u : 0u);
}
void user32_IsDialogMessageW(Marshaler& m, DialogManager& mgr) { is_dialog_message_thunk(m, mgr, false); }
void user32_IsDialogMessageA(Marshaler& m, DialogManager& mgr) { is_dialog_message_thunk(m, mgr, true); }

constexpr ExportRow<DialogManager> kDialogKeyboardExports[] = {
    row<DialogManager, user32_IsDialogMessageW>("IsDialogMessageW", 0, 8),
    row<DialogManager, user32_IsDialogMessageA>("IsDialogMessageA", 0, 8),
    // Undecorated GetProcAddress("IsDialogMessage") is the A form.
    row<DialogManager, user32_IsDialogMessageA>("IsDialogMessage", 0, 8),
};
} // namespace

void append_dialog_keyboard_exports(DllExports& exports, DialogManager& mgr) {
    append_rows(exports, kDialogKeyboardExports, mgr);
}

} // namespace vitreo::winapi::user32
