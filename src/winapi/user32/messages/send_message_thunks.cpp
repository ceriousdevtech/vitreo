// SPDX-License-Identifier: LGPL-2.1-only

/// @file send_message_thunks.cpp
/// @brief SendMessageW/SendMessageA thunks and the marshaled-control entry point.

#include "winapi/user32/user32_internal.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "winapi/user32/messages/message_send_internal.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/messages/ansi_char_message.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/model/diag_flags.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "winapi/user32/messages/cross_process_send.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include <unistd.h>
#include <algorithm>
#include <pthread.h>
#include <cstdlib>
#include <optional>
#include <string>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline user32 {

// EN_CHANGE notification code for edit controls
constexpr u32 EN_CHANGE = 0x0300;
constexpr u16 EDIT_CLASS_ORDINAL = 0x0081;

static void send_en_change_if_edit_control(MessageSendManager& msm,
                                           windowing::HWND hwnd) {
    auto* win_data = msm.window_data(hwnd);
    if (!win_data || (win_data->class_atom != EDIT_CLASS_ORDINAL && win_data->native_control_class != L"Edit")) {
        return;
    }

    windowing::HWND parent = win_data->parent;
    u32 ctrl_id = win_data->ctrl_id;
    if (parent == windowing::HWND_DESKTOP ||
        parent == windowing::NULL_HWND || ctrl_id == 0) {
        return;
    }

    u64 cmd_wp = (static_cast<u64>(EN_CHANGE) << 16) | ctrl_id;
    VITREO_TRACE("[send] EN_CHANGE ctrl_id=%u -> parent=0x%x\n",
                 ctrl_id, parent);
    msm.send_message(parent, windowing::WM::COMMAND,
                     cmd_wp, static_cast<u64>(hwnd));
}

void impl_SendMessageW(Marshaler& m, MessageSendManager& msm) {
    if (send_message_to_peer_window(m, msm, /*ansi=*/false)) return;
    auto hwnd   = static_cast<windowing::HWND>(m.arg(0));
    auto msg    = static_cast<u32>(m.arg(1));
    auto wParam = m.arg(2);
    auto lParam = m.arg(3);

    // Class procedures that own their control's state come first.
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_richedit_control(m, hwnd, msg, wParam, lParam, /*ansi=*/false)) {
        return;
    }
    if (msm.dispatch_button_control(m, hwnd, msg, wParam, lParam, /*force_native=*/false)) {
        return;
    }
    if (msm.dispatch_syslink_control(m, hwnd, msg, wParam, lParam,
                                     /*ansi=*/false, /*force_native=*/false)) {
        return;
    }
    if (msm.dispatch_edit_control(m, hwnd, msg, wParam, lParam,
                                  /*ansi=*/false, /*force_native=*/false)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_rebar_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && try_handle_toolbar(m, msm, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_trackbar_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && try_handle_statusbar(m, msm, hwnd, msg, wParam, lParam, false)) return;
    // SysListView32 (+ its header) and ComboBoxEx32 class procedures when no
    // window procedure is installed; a subclassed control reaches them
    // through CallWindowProc (dispatch_marshaled_control).
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_listview_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_comboex_control(m, hwnd, msg, wParam, lParam, false)) return;
    if (msm.dispatch_tooltip_control(m, hwnd, msg, wParam, lParam)) return;

    if (try_handle_edit_setsel(m, msm, hwnd, msg, wParam, lParam)) {
        return;
    }

    if (msm.dispatch_progress_range(m, hwnd, msg, wParam, lParam,
                                    /*force_native=*/false)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_tab_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/false)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_header_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/false)) {
        return;
    }
    // SysTreeView32's class procedure (A and W messages; PuTTY is ANSI).
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_treeview_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/false)) {
        return;
    }
    // The LISTBOX class procedure (control_owner_draw_list.cpp).
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_owner_draw_list(
            m, hwnd, msg, wParam, lParam, /*force_native=*/false, /*ansi=*/false)) {
        return;
    }

    if (windowing::diag::win_diag())
        fprintf(stderr, "[snd-W] hwnd=0x%x msg=0x%x wParam=0x%llx lParam=0x%llx\n",
                hwnd, msg, (unsigned long long)wParam, (unsigned long long)lParam);

    // ── WM_GETTEXT on controls without wndproc ──────────────────────────
    // Read the Cocoa control's text and write UTF-16 to the guest buffer.
    if (msg == windowing::WM::GETTEXT && msm.wndproc_for(hwnd) == 0 && lParam != 0) {
        u32 max_chars = static_cast<u32>(wParam);
        if (max_chars == 0) { m.set_return(0u); return; }
        std::wstring text = msm.get_control_text(hwnd);
        if (text.size() > static_cast<size_t>(max_chars - 1))
            text.resize(max_chars - 1);
        std::string utf8 = wstring_to_utf8(text);
        VITREO_TRACE( "[send] WM_GETTEXT hwnd=0x%x max=%u -> \"%s\" (%zu chars)\n",
                     hwnd, max_chars, utf8.c_str(), text.size());
        (void)m.write_wide_string(static_cast<GuestAddr>(lParam), utf8);
        m.set_return(static_cast<u64>(text.size()));
        return;
    }

    // ── WM_GETTEXTLENGTH on controls without wndproc ────────────────────
    if (msg == windowing::WM::GETTEXTLENGTH && msm.wndproc_for(hwnd) == 0) {
        std::wstring text = msm.get_control_text(hwnd);
        m.set_return(static_cast<u64>(text.size()));
        return;
    }

    // ── WM_SETTEXT on controls without wndproc ──────────────────────────
    // Update the Cocoa UI, then send EN_CHANGE to the parent so dialog
    // procedures that track the edit control's text stay in sync.
    if (msg == windowing::WM::SETTEXT && msm.wndproc_for(hwnd) == 0 && lParam != 0) {
        auto str_res = m.read_wide_string(static_cast<GuestAddr>(lParam));
        if (str_res.is_ok()) {
            std::wstring ws = ansi_text::text_from_utf8(str_res.value());
            if (auto* win = msm.window_data(hwnd)) {
                win->title = ws;
            }
            (void)msm.set_control_text(hwnd, ws);

            // Mirror Windows behavior: WM_SETTEXT notifies parent only for EDIT controls.
            send_en_change_if_edit_control(msm, hwnd);

            m.set_return(1u);
            return;
        }
        m.set_return(0u);
        return;
    }


    // ── ComboBox/ListBox messages (shared handler; W = wide strings) ─────
    if (try_handle_combolist(m, msm, hwnd, msg, wParam, lParam, /*ansi=*/false)) return;

    // Always-on: trace SendMessage for notification/command messages to dialog HWNDs
    if (message_send_diag_logs_enabled() && (msg == 0x004E || msg == 0x0111 || msg == 0x0010 || (msg >= 0x0400 && msg <= 0x04FF))) {
        std::fprintf(stderr,
            "[send-diag] SendMessageW hwnd=0x%x msg=0x%x wParam=0x%llx lParam=0x%llx wndproc=0x%llx\n",
            hwnd, msg,
            static_cast<unsigned long long>(wParam),
            static_cast<unsigned long long>(lParam),
            static_cast<unsigned long long>(msm.wndproc_for(hwnd)));
    }
    u64 result = msm.send_message(hwnd, msg, wParam, lParam);
    // Always-on: trace SendMessage return for notification messages
    if (message_send_diag_logs_enabled() && (msg == 0x004E || msg == 0x0111 || (msg >= 0x0400 && msg <= 0x04FF))) {
        std::fprintf(stderr,
            "[send-diag] SendMessageW result: hwnd=0x%x msg=0x%x -> 0x%llx\n",
            hwnd, msg, static_cast<unsigned long long>(result));
    }
    m.set_return(static_cast<u64>(result));
}

bool MessageSendManager::dispatch_marshaled_control(Marshaler& m, windowing::HWND hwnd,
                                                    u32 msg, u64 wParam, u64 lParam, bool ansi,
                                                    bool force_native) {
    // ComboBoxEx32 and its edit child first: the edit's Enter/Esc end the
    // ComboBoxEx edit before the Edit class sees them.
    if (dispatch_comboex_control(m, hwnd, msg, wParam, lParam, ansi)) return true;
    // SysTreeView32, and its label-editing Edit (Enter / Esc end the edit
    // before the Edit class sees them).
    if (dispatch_treeview_control(m, hwnd, msg, wParam, lParam, ansi)) return true;
    // The LISTBOX class procedure (control_owner_draw_list.cpp).
    if (dispatch_owner_draw_list(m, hwnd, msg, wParam, lParam, force_native, ansi)) return true;
    // The Rich Edit classes' procedure (a superclass or subclass forwards here).
    if ((force_native || wndproc_for(hwnd) == 0) &&
        dispatch_richedit_control(m, hwnd, msg, wParam, lParam, ansi)) {
        return true;
    }
    if (dispatch_dialog_keys(m, hwnd, msg, wParam, lParam, force_native)) return true;
    if (dispatch_button_control(m, hwnd, msg, wParam, lParam, force_native)) return true;
    if (dispatch_syslink_control(m, hwnd, msg, wParam, lParam, ansi, force_native)) return true;
    if (dispatch_edit_control(m, hwnd, msg, wParam, lParam, ansi, force_native)) return true;
    if (dispatch_progress_range(m, hwnd, msg, wParam, lParam, force_native)) return true;
    if (dispatch_rebar_control(m, hwnd, msg, wParam, lParam)) return true;
    if (try_handle_toolbar(m, *this, hwnd, msg, wParam, lParam)) return true;
    if (dispatch_trackbar_control(m, hwnd, msg, wParam, lParam)) return true;
    if (try_handle_statusbar(m, *this, hwnd, msg, wParam, lParam, ansi)) return true;
    if (dispatch_listview_control(m, hwnd, msg, wParam, lParam)) return true;
    if (dispatch_tab_control(m, hwnd, msg, wParam, lParam, ansi)) return true;
    if (dispatch_header_control(m, hwnd, msg, wParam, lParam, ansi)) return true;
    if (dispatch_tooltip_control(m, hwnd, msg, wParam, lParam)) return true;
    if (try_handle_edit_setsel(m, *this, hwnd, msg, wParam, lParam)) {
        return true;
    }
    // The ComboBox class's own geometry (field height, dropped height).
    if (dispatch_combobox_geometry(m, hwnd, msg, wParam, lParam, force_native)) return true;
    // ComboBox/ListBox population + queries (need the Marshaler for guest strings).
    if (try_handle_combolist(m, *this, hwnd, msg, wParam, lParam, ansi, force_native)) {
        return true;
    }
    // Button-check, static-image, and progress-bar messages (no guest
    // strings). SendDlgItemMessage relies on this even when a control is
    // lightly subclassed (BM_GETCHECK included).
    u64 result = 0;
    if (handle_control_message(hwnd, msg, wParam, lParam, result)) {
        m.set_return(result);
        return true;
    }
    return false;
}

void impl_SendMessageA(Marshaler& m, MessageSendManager& msm) {
    if (send_message_to_peer_window(m, msm, /*ansi=*/true)) return;
    auto hwnd   = static_cast<windowing::HWND>(m.arg(0));
    auto msg    = static_cast<u32>(m.arg(1));
    auto wParam = m.arg(2);
    auto lParam = m.arg(3);

    // Class procedures that own their control's state come first.
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_richedit_control(m, hwnd, msg, wParam, lParam, /*ansi=*/true)) {
        return;
    }
    if (msm.dispatch_button_control(m, hwnd, msg, wParam, lParam, /*force_native=*/false)) {
        return;
    }
    if (msm.dispatch_syslink_control(m, hwnd, msg, wParam, lParam,
                                     /*ansi=*/true, /*force_native=*/false)) {
        return;
    }
    if (msm.dispatch_edit_control(m, hwnd, msg, wParam, lParam,
                                  /*ansi=*/true, /*force_native=*/false)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_rebar_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && try_handle_toolbar(m, msm, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_trackbar_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && try_handle_statusbar(m, msm, hwnd, msg, wParam, lParam, true)) return;
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_listview_control(m, hwnd, msg, wParam, lParam)) return;
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_comboex_control(m, hwnd, msg, wParam, lParam, true)) return;

    if (try_handle_edit_setsel(m, msm, hwnd, msg, wParam, lParam)) {
        return;
    }

    if (msm.dispatch_progress_range(m, hwnd, msg, wParam, lParam,
                                    /*force_native=*/false)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_tab_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/true)) {
        return;
    }
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_header_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/true)) {
        return;
    }
    // SysTreeView32's class procedure (A and W messages; PuTTY is ANSI).
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_treeview_control(
            m, hwnd, msg, wParam, lParam, /*ansi=*/true)) {
        return;
    }
    // The LISTBOX class procedure (control_owner_draw_list.cpp).
    if (msm.wndproc_for(hwnd) == 0 && msm.dispatch_owner_draw_list(
            m, hwnd, msg, wParam, lParam, /*force_native=*/false, /*ansi=*/true)) {
        return;
    }

    if (windowing::diag::win_diag())
        fprintf(stderr, "[snd-A] hwnd=0x%x msg=0x%x wParam=0x%llx lParam=0x%llx\n",
                hwnd, msg, (unsigned long long)wParam, (unsigned long long)lParam);


    // ── ComboBox/ListBox messages (shared handler; A = ANSI strings) ─────
    if (try_handle_combolist(m, msm, hwnd, msg, wParam, lParam, /*ansi=*/true)) return;

    // ── WM_GETTEXT (ANSI) on controls without wndproc ───────────────────
    if (msg == windowing::WM::GETTEXT && msm.wndproc_for(hwnd) == 0 && lParam != 0) {
        u32 max_chars = static_cast<u32>(wParam);
        if (max_chars == 0) { m.set_return(0u); return; }
        std::wstring text = msm.get_control_text(hwnd);
        std::string utf8 = wstring_to_utf8(text);
        if (utf8.size() > static_cast<size_t>(max_chars - 1))
            utf8.resize(max_chars - 1);
        VITREO_TRACE( "[send] WM_GETTEXT(A) hwnd=0x%x max=%u -> \"%s\"\n",
                     hwnd, max_chars, utf8.c_str());
        (void)m.write_ansi_string(static_cast<GuestAddr>(lParam), utf8);
        m.set_return(static_cast<u64>(utf8.size()));
        return;
    }

    // ── WM_GETTEXTLENGTH (ANSI) on controls without wndproc ─────────────
    if (msg == windowing::WM::GETTEXTLENGTH && msm.wndproc_for(hwnd) == 0) {
        std::wstring text = msm.get_control_text(hwnd);
        std::string utf8 = wstring_to_utf8(text);
        m.set_return(static_cast<u64>(utf8.size()));
        return;
    }

    // ── WM_SETTEXT (ANSI) on controls without wndproc ───────────────────
    if (msg == windowing::WM::SETTEXT && msm.wndproc_for(hwnd) == 0 && lParam != 0) {
        auto str_res = m.read_ansi_string(static_cast<GuestAddr>(lParam));
        if (str_res.is_ok()) {
            std::wstring ws = ansi_text::text_from_acp(str_res.value());
            if (auto* win = msm.window_data(hwnd)) {
                win->title = ws;
            }
            (void)msm.set_control_text(hwnd, ws);

            // Mirror Windows behavior: WM_SETTEXT notifies parent only for EDIT controls.
            send_en_change_if_edit_control(msm, hwnd);

            m.set_return(1u);
            return;
        }
        m.set_return(0u);
        return;
    }

    // ── ComboBox/ListBox messages (ANSI) ─────────────────────────────────
    if (msm.wndproc_for(hwnd) == 0) {
        switch (msg) {
        case CB_ADDSTRING:
        case CB_INSERTSTRING:
        case LB_ADDSTRING:
        case LB_INSERTSTRING: {
            std::wstring ws;
            if (lParam != 0) {
                auto str_res = m.read_ansi_string(static_cast<GuestAddr>(lParam));
                if (str_res.is_ok()) {
                    ws = ansi_text::text_from_acp(str_res.value());
                }
            }
            i32 index = (msg == CB_INSERTSTRING || msg == LB_INSERTSTRING)
                ? static_cast<i32>(wParam)
                : -1;
            i32 out = (msg == LB_ADDSTRING || msg == LB_INSERTSTRING)
                ? msm.bridge().listbox_add_item(hwnd, ws, index)
                : msm.bridge().combo_add_item(hwnd, ws, index);
            m.set_return(static_cast<u64>(static_cast<i32>(out)));
            return;
        }
        case CB_RESETCONTENT:
        case LB_RESETCONTENT: {
            bool ok = (msg == LB_RESETCONTENT)
                ? msm.bridge().listbox_reset_content(hwnd)
                : msm.bridge().combo_reset_content(hwnd);
            (void)ok;
            m.set_return(0u);
            return;
        }
        case CB_GETCOUNT:
        case LB_GETCOUNT: {
            i32 count = (msg == LB_GETCOUNT)
                ? msm.bridge().listbox_get_count(hwnd)
                : msm.bridge().combo_get_count(hwnd);
            m.set_return(static_cast<u64>(static_cast<i32>(count)));
            return;
        }
        case CB_SETCURSEL:
        case LB_SETCURSEL: {
            i32 idx = static_cast<i32>(wParam);
            i32 sel = (msg == LB_SETCURSEL)
                ? msm.bridge().listbox_set_cur_sel(hwnd, idx)
                : msm.bridge().combo_set_cur_sel(hwnd, idx);
            m.set_return(static_cast<u64>(static_cast<i32>(sel)));
            return;
        }
        case CB_GETCURSEL:
        case LB_GETCURSEL: {
            i32 sel = (msg == LB_GETCURSEL)
                ? msm.bridge().listbox_get_cur_sel(hwnd)
                : msm.bridge().combo_get_cur_sel(hwnd);
            m.set_return(static_cast<u64>(static_cast<i32>(sel)));
            return;
        }
        case CB_GETLBTEXTLEN:
        case LB_GETTEXTLEN: {
            i32 idx = static_cast<i32>(wParam);
            std::wstring ws = (msg == LB_GETTEXTLEN)
                ? msm.bridge().listbox_get_item_text(hwnd, idx)
                : msm.bridge().combo_get_item_text(hwnd, idx);
            std::string utf8 = wstring_to_utf8(ws);
            i32 len = utf8.empty() ? CB_ERR : static_cast<i32>(utf8.size());
            m.set_return(static_cast<u64>(static_cast<i32>(len)));
            return;
        }
        case CB_GETLBTEXT:
        case LB_GETTEXT: {
            i32 idx = static_cast<i32>(wParam);
            std::wstring ws = (msg == LB_GETTEXT)
                ? msm.bridge().listbox_get_item_text(hwnd, idx)
                : msm.bridge().combo_get_item_text(hwnd, idx);
            if (ws.empty() || lParam == 0) {
                m.set_return(static_cast<u64>(static_cast<i32>(CB_ERR)));
                return;
            }
            std::string utf8 = wstring_to_utf8(ws);
            (void)m.write_ansi_string(static_cast<GuestAddr>(lParam), utf8);
            m.set_return(static_cast<u64>(static_cast<i32>(utf8.size())));
            return;
        }
        case LB_DELETESTRING: {
            i32 idx = static_cast<i32>(wParam);
            i32 remaining = msm.bridge().listbox_delete_item(hwnd, idx);
            m.set_return(static_cast<u64>(static_cast<i32>(remaining)));
            return;
        }
        default:
            break;
        }
    }

    // For all other messages, delegate to the W send_message path
    // Always-on: trace SendMessage for notification/command messages
    if (message_send_diag_logs_enabled() && (msg == 0x004E || msg == 0x0111 || msg == 0x0010 || (msg >= 0x0400 && msg <= 0x04FF))) {
        std::fprintf(stderr,
            "[send-diag] SendMessageA hwnd=0x%x msg=0x%x wParam=0x%llx lParam=0x%llx wndproc=0x%llx\n",
            hwnd, msg,
            static_cast<unsigned long long>(wParam),
            static_cast<unsigned long long>(lParam),
            static_cast<unsigned long long>(msm.wndproc_for(hwnd)));
    }
    u64 result = msm.send_message(hwnd, msg, wParam, lParam);
    if (message_send_diag_logs_enabled() && (msg == 0x004E || msg == 0x0111 || (msg >= 0x0400 && msg <= 0x04FF))) {
        std::fprintf(stderr,
            "[send-diag] SendMessageA result: hwnd=0x%x msg=0x%x -> 0x%llx\n",
            hwnd, msg, static_cast<unsigned long long>(result));
    }
    m.set_return(static_cast<u64>(result));
}

} // namespace vitreo::winapi::user32
