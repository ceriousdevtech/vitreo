// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_icon_clipboard_window.cpp
/// @brief user32 extended export table, slice "icon_clipboard_window".
///
/// Batch-2 icon, clipboard, DDE-param, window-management, timer, dialog, hook, MDI and system-parameter entries.
///
/// One contiguous run of the former create_user32_ext_thunks body, moved
/// verbatim; user32_ext_registration.cpp calls the slices in registration
/// order.

#include "winapi/user32/registration/registration_parts.hpp"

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

void user32_DrawIconEx(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    mgr.impl_DrawIconEx(m);
}

void user32_DrawIcon(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    mgr.impl_DrawIcon(m);
}

void user32_DestroyIcon(Marshaler& m, User32ExtManager& mgr) {
    // DestroyIcon(NULL): FALSE, last error untouched (s3gdi_icon_probe).
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_DestroyIcon(m);
}

void user32_CreateCursor(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0 && m.arg(4) == 0 && m.arg(5) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
    mgr.impl_CreateCursor(m);
}

void user32_DestroyCursor(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_DestroyCursor(m);
}

void user32_GetIconInfoExW(Marshaler& m, User32ExtManager& mgr) {
    mgr.impl_GetIconInfoEx(m, true);
}

void user32_GetIconInfoExA(Marshaler& m, User32ExtManager& mgr) {
    mgr.impl_GetIconInfoEx(m, false);
}

void user32_RegisterClipboardFormatW(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
    mgr.impl_RegisterClipboardFormatW(m);
}

void user32_RegisterClipboardFormatA(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    mgr.impl_RegisterClipboardFormatA(m);
}

void user32_UpdateLayeredWindow(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    mgr.impl_UpdateLayeredWindow(m);
}

void user32_UpdateLayeredWindowIndirect(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0 || m.arg_ptr(1) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    mgr.impl_UpdateLayeredWindowIndirect(m);
}

void user32_BringWindowToTop(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    mgr.impl_BringWindowToTop(m);
}

void user32_SetWindowPlacement(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    mgr.impl_SetWindowPlacement(m);
}

void user32_EndDeferWindowPos(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_DWP_HANDLE); m.set_return(0); return; }
    mgr.impl_EndDeferWindowPos(m);
}

void user32_GetTopWindow(Marshaler& m, User32ExtManager& mgr) {
    // Measured (gettopwindow_invalid): ERROR_INVALID_WINDOW_HANDLE.
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    if (hwnd != 0 && !mgr.window_exists(hwnd)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    mgr.impl_GetTopWindow(m);
}

void user32_GetLastActivePopup(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
    mgr.impl_GetLastActivePopup(m);
}

void user32_SetRectEmpty(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_SetRectEmpty(m);
}

void user32_SubtractRect(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_SubtractRect(m);
}

void user32_IsChild(Marshaler& m, User32ExtManager& mgr) {
    // Measured (ischild_invalid): an invalid parent is
    // ERROR_INVALID_WINDOW_HANDLE.
    const auto parent = static_cast<windowing::HWND>(m.arg(0));
    if (!mgr.window_exists(parent)) {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    mgr.impl_IsChild(m);
}

void user32_DrawTextExA(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_DrawTextExA(m);
}

void user32_DrawTextExW(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_DrawTextExW(m);
}

void user32_TabbedTextOutA(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_TabbedTextOutA(m);
}

void user32_TabbedTextOutW(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_TabbedTextOutW(m);
}

void user32_GrayStringA(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_GrayStringA(m);
}

void user32_GrayStringW(Marshaler& m, User32ExtManager& mgr) {
    if (m.arg(0) == 0) { m.set_return(0); return; }
    mgr.impl_GrayStringW(m);
}

constexpr ExportRow<User32ExtManager> kIconClipboardWindowExports[] = {
    // --- Icon/Cursor APIs ---
    row<User32ExtManager, &User32ExtManager::impl_CopyIcon>("CopyIcon", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetIconInfo>("GetIconInfo", 0, 8),
    row<User32ExtManager, user32_DrawIconEx>("DrawIconEx", 0, 36),
    row<User32ExtManager, &User32ExtManager::impl_CopyImage>("CopyImage", 0, 20),
    row<User32ExtManager, user32_DrawIcon>("DrawIcon", 0, 16),
    row<User32ExtManager, user32_DestroyIcon>("DestroyIcon", 0, 4),
    row<User32ExtManager, user32_CreateCursor>("CreateCursor", 0, 28),
    row<User32ExtManager, user32_DestroyCursor>("DestroyCursor", 0, 4),
    row<User32ExtManager, user32_GetIconInfoExW>("GetIconInfoExW", 0, 8),
    row<User32ExtManager, user32_GetIconInfoExA>("GetIconInfoExA", 0, 8),

    // --- Clipboard APIs ---
    row<User32ExtManager, user32_RegisterClipboardFormatW>("RegisterClipboardFormatW", 0, 4),
    row<User32ExtManager, user32_RegisterClipboardFormatA>("RegisterClipboardFormatA", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_IsClipboardFormatAvailable>("IsClipboardFormatAvailable", 0, 4),

    // --- DDE APIs ---
    row<User32ExtManager, &User32ExtManager::impl_PackDDElParam>("PackDDElParam", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_FreeDDElParam>("FreeDDElParam", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetComboBoxInfo>("GetComboBoxInfo", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_UnpackDDElParam>("UnpackDDElParam", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_ReuseDDElParam>("ReuseDDElParam", 0, 20),

    // --- Window Management APIs ---
    row<User32ExtManager, user32_UpdateLayeredWindow>("UpdateLayeredWindow", 0, 36),
    row<User32ExtManager, user32_UpdateLayeredWindowIndirect>("UpdateLayeredWindowIndirect", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetLayeredWindowAttributes>("SetLayeredWindowAttributes", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_SetParent>("SetParent", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_LockWindowUpdate>("LockWindowUpdate", 0, 4),
    row<User32ExtManager, user32_BringWindowToTop>("BringWindowToTop", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetWindowRgn>("SetWindowRgn", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetWindowRgn>("GetWindowRgn", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetWindowRgnBox>("GetWindowRgnBox", 0, 8),
    row<User32ExtManager, user32_SetWindowPlacement>("SetWindowPlacement", 0, 8),
    // CloseWindow minimizes; OpenIcon restores (window_pos.cpp).
    row<User32ExtManager, &User32ExtManager::impl_CloseWindow>("CloseWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_OpenIcon>("OpenIcon", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_BeginDeferWindowPos>("BeginDeferWindowPos", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_DeferWindowPos>("DeferWindowPos", 0, 32),
    row<User32ExtManager, user32_EndDeferWindowPos>("EndDeferWindowPos", 0, 4),
    row<User32ExtManager, user32_GetTopWindow>("GetTopWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetWindow>("GetWindow", 0, 8),
    row<User32ExtManager, user32_GetLastActivePopup>("GetLastActivePopup", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetActiveWindow>("SetActiveWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_WindowFromPoint>("WindowFromPoint", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_ChildWindowFromPointEx>("ChildWindowFromPointEx", 0, 16),

    // --- Timer/Message APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetDoubleClickTime>("GetDoubleClickTime", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_GetMessageTime>("GetMessageTime", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_NotifyWinEvent>("NotifyWinEvent", 0, 16),

    // --- Rect Utility APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetUpdateRect>("GetUpdateRect", 0, 12),
    // int GetUpdateRgn(HWND hWnd, HRGN hRgn, BOOL bErase)
    // Report SIMPLEREGION when PaintingManager has a pending update, else
    // NULLREGION. Full HRGN geometry is still not modelled.
    row<User32ExtManager, &User32ExtManager::impl_GetUpdateRgn>("GetUpdateRgn", 0, 12),
    row<User32ExtManager, user32_SetRectEmpty>("SetRectEmpty", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_AdjustWindowRectEx>("AdjustWindowRectEx", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_EqualRect>("EqualRect", 0, 8),
    row<User32ExtManager, user32_SubtractRect>("SubtractRect", 0, 12),

    // --- Class APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetClassLongW>("GetClassLongW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetClassLongPtrW>("GetClassLongPtrW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetClassNameW>("GetClassNameW", 0, 12),
    row<User32ExtManager, user32_IsChild>("IsChild", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetDlgCtrlID>("GetDlgCtrlID", 0, 4),

    // --- Dialog APIs ---
    row<User32ExtManager, &User32ExtManager::impl_CreateDialogIndirectParamW>("CreateDialogIndirectParamW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_GetNextDlgTabItem>("GetNextDlgTabItem", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetNextDlgGroupItem>("GetNextDlgGroupItem", 0, 12),

    // --- Hook APIs ---
    row<User32ExtManager, &User32ExtManager::impl_SetWindowsHookExW>("SetWindowsHookExW", 0, 16),
    // SetWindowsHookExA -- same HOOKPROC calling convention as W for
    // filter/CBT/etc. hooks (string-typed hooks are rare for games).
    row<User32ExtManager, &User32ExtManager::impl_SetWindowsHookExW>("SetWindowsHookExA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_CallMsgFilterW>("CallMsgFilterW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CallMsgFilterW>("CallMsgFilterA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CallNextHookEx>("CallNextHookEx", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_UnhookWindowsHookEx>("UnhookWindowsHookEx", 0, 4),

    // --- Drawing APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetSysColorBrush>("GetSysColorBrush", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_DrawStateW>("DrawStateW", 0, 40),
    row<User32ExtManager, &User32ExtManager::impl_DrawStateA>("DrawStateA", 0, 40),
    row<User32ExtManager, user32_DrawTextExA>("DrawTextExA", 0, 24),
    row<User32ExtManager, user32_DrawTextExW>("DrawTextExW", 0, 24),
    row<User32ExtManager, user32_TabbedTextOutA>("TabbedTextOutA", 0, 32),
    row<User32ExtManager, user32_TabbedTextOutW>("TabbedTextOutW", 0, 32),
    row<User32ExtManager, user32_GrayStringA>("GrayStringA", 0, 36),
    row<User32ExtManager, user32_GrayStringW>("GrayStringW", 0, 36),
    row<User32ExtManager, &User32ExtManager::impl_DrawEdge>("DrawEdge", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_DrawFrameControl>("DrawFrameControl", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_GetWindowDC>("GetWindowDC", 0, 4),

    // --- MDI APIs ---
    row<User32ExtManager, &User32ExtManager::impl_DefFrameProcW>("DefFrameProcW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_DefMDIChildProcW>("DefMDIChildProcW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_TranslateMDISysAccel>("TranslateMDISysAccel", 0, 8),

    // --- Character APIs ---
    // CharUpperBuffW: create_resource_thunks (USER's case table).
    row<User32ExtManager, &User32ExtManager::impl_IsCharLowerW>("IsCharLowerW", 0, 4),

    // --- System Parameters ---
    row<User32ExtManager, &User32ExtManager::impl_SystemParametersInfoA>("SystemParametersInfoA", 0, 16),
};

}  // namespace

void add_user32_ext_exports_icon_clipboard_window(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kIconClipboardWindowExports, mgr);
}

} // namespace vitreo::winapi::user32
