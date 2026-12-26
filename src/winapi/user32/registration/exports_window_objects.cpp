// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_window_objects.cpp
/// @brief user32 extended export table, slice "window_objects".
///
/// Window and class longs, window stations, desktops, monitors, and the menu,
/// mouse-capture and accelerator exports.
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

void user32_SetWindowLongA(Marshaler& m, User32ExtManager& mgr) { mgr.window_long_set(m, false, true); }

void user32_GetWindowLongA(Marshaler& m, User32ExtManager& mgr) { mgr.window_long_get(m, false, true); }

void user32_SetWindowPos(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_SetWindowPos(m); }

void user32_MoveWindow(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_MoveWindow(m); }

void user32_TrackPopupMenuEx(Marshaler& m, User32ExtManager& mgr) { mgr.track_popup_menu(m, true); }

void user32_SetClassLongA(Marshaler& m, User32ExtManager& mgr) { mgr.class_long_set(m, 4); }

void user32_AllowSetForegroundWindow(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_AllowSetForegroundWindow(m); }

void user32_GetMonitorInfoW(Marshaler& m, User32ExtManager& mgr) {
        // GetMonitorInfo(NULL): measured ERROR_INVALID_MONITOR_HANDLE (1461).
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_MONITOR_HANDLE); m.set_return(0); return; }
        mgr.impl_GetMonitorInfoW(m); }

void user32_GetMonitorInfoA(Marshaler& m, User32ExtManager& mgr) {
        // GetMonitorInfo(NULL): measured ERROR_INVALID_MONITOR_HANDLE (1461).
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_MONITOR_HANDLE); m.set_return(0); return; }
        mgr.impl_GetMonitorInfoA(m); }

void user32_CheckMenuRadioItem(Marshaler& m, User32ExtManager& mgr) {
            if (m.arg(0) == 0) {
                set_last_error(error_codes::ERROR_INVALID_MENU_HANDLE);
                m.set_return(0u);
                return;
            }
            mgr.impl_CheckMenuRadioItem(m);
        }

void user32_LoadMenuW(Marshaler& m, User32ExtManager& mgr) {
            if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_RESOURCE_NAME_NOT_FOUND); m.set_return(0); return; }
            mgr.impl_LoadMenuW(m);
            }

constexpr ExportRow<User32ExtManager> kWindowObjectsExports[] = {
    row<User32ExtManager, &User32ExtManager::impl_MapDialogRect>("MapDialogRect", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_MapWindowPoints>("MapWindowPoints", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_MessageBoxIndirectW>("MessageBoxIndirectW", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_OpenClipboard>("OpenClipboard", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_RemovePropA>("RemovePropA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_RemovePropW>("RemovePropW", 0, 8),
    // EnumProps(A/W): (HWND, PROPENUMPROC); EnumPropsEx(A/W): (HWND,
    // PROPENUMPROCEX, LPARAM) -- winuser.h.
    row<User32ExtManager, &User32ExtManager::impl_EnumPropsA>("EnumPropsA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_EnumPropsW>("EnumPropsW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_EnumPropsExA>("EnumPropsExA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_EnumPropsExW>("EnumPropsExW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_ScreenToClient>("ScreenToClient", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_DrawFocusRect>("DrawFocusRect", 0, 8),
    // A NULL window releases a screen DC ("ReleaseDC(NULL, screen)=1").
    row<User32ExtManager, &User32ExtManager::impl_ReleaseDC>("ReleaseDC", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetClassLongW>("SetClassLongW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetClassLongPtrW>("SetClassLongPtrW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SystemParametersInfoW>("SystemParametersInfoW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_SetClipboardData>("SetClipboardData", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetClipboardViewer>("SetClipboardViewer", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetCursor>("SetCursor", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetSystemCursor>("SetSystemCursor", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetPropA>("SetPropA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetPropW>("SetPropW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetTimer>("SetTimer", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_KillTimer>("KillTimer", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetWindowLongW>("SetWindowLongW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetWindowLongPtrW>("SetWindowLongPtrW", 0, 12),
    // The A forms differ for GWLP_WNDPROC: installing a procedure through
    // them makes the window an ANSI window (IsWindowUnicode).
    row<User32ExtManager, user32_SetWindowLongA>("SetWindowLongA", 0, 12),
    row<User32ExtManager, user32_GetWindowLongA>("GetWindowLongA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CallWindowProcA>("CallWindowProcA", 0, 20),
    row<User32ExtManager, user32_SetWindowPos>("SetWindowPos", 0, 28),
    row<User32ExtManager, user32_MoveWindow>("MoveWindow", 0, 24),
    row<User32ExtManager, &User32ExtManager::impl_GetParent>("GetParent", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_TrackPopupMenu>("TrackPopupMenu", 0, 28),
    // BOOL TrackPopupMenuEx(HMENU, UINT uFlags, int x, int y, HWND,
    //                       LPTPMPARAMS lptpm) -- 6 args, not TrackPopupMenu's
    // 7. Registering it with the stub's stdcall_bytes=0 left the caller's
    // stack 24 bytes deep. Popup tracking itself is unimplemented; both
    // entry points report the same FALSE.
    row<User32ExtManager, user32_TrackPopupMenuEx>("TrackPopupMenuEx", 0, 24),
    row<User32ExtManager, &User32ExtManager::impl_RealGetWindowClassW>("RealGetWindowClassW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_RealGetWindowClassA>("RealGetWindowClassA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_IsHungAppWindow>("IsHungAppWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_RegisterTouchWindow>("RegisterTouchWindow", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_UnregisterTouchWindow>("UnregisterTouchWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_IsTouchWindow>("IsTouchWindow", 0, 8),
    // BOOL GetTouchInputInfo(HTOUCHINPUT, UINT, PTOUCHINPUT, int)
    row<User32ExtManager, &User32ExtManager::impl_GetTouchInputInfo>("GetTouchInputInfo", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_wsprintfA>("wsprintfA", 0, 0), // cdecl
    row<User32ExtManager, &User32ExtManager::impl_wsprintfW>("wsprintfW", 0, 0), // cdecl
    // wvsprintfA/W(lpOut, lpFmt, va_list) -- stdcall, 3 args (12 bytes)
    row<User32ExtManager, &User32ExtManager::impl_wvsprintfA>("wvsprintfA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_wvsprintfW>("wvsprintfW", 0, 12),
    // WaitForInputIdle(hProcess, dwMilliseconds) -- Learn: 0 when idle,
    // WAIT_TIMEOUT, or WAIT_FAILED (user32_windows_probe wfii_*).
    row<User32ExtManager, &User32ExtManager::impl_WaitForInputIdle>("WaitForInputIdle", 0, 8),
    // SetClassLongA/W(hWnd, nIndex, dwNewLong); the W entry is registered
    // above. The class record is real (WindowClassManager): see
    // User32ExtManager::class_long_set.
    row<User32ExtManager, user32_SetClassLongA>("SetClassLongA", 0, 12),
    row<User32ExtManager, user32_AllowSetForegroundWindow>("AllowSetForegroundWindow", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_EnumChildWindows>("EnumChildWindows", 0, 12),
    row<User32ExtManager, user32_GetMonitorInfoW>("GetMonitorInfoW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetProcessWindowStation>("GetProcessWindowStation", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_CreateWindowStationW>("CreateWindowStationW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_OpenWindowStationW>("OpenWindowStationW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetProcessWindowStation>("SetProcessWindowStation", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_CloseWindowStation>("CloseWindowStation", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetThreadDesktop>("GetThreadDesktop", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_CreateDesktopW>("CreateDesktopW", 0, 24),
    row<User32ExtManager, &User32ExtManager::impl_SetThreadDesktop>("SetThreadDesktop", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SwitchDesktop>("SwitchDesktop", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetUserObjectSecurity>("GetUserObjectSecurity", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_SetUserObjectSecurity>("SetUserObjectSecurity", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetUserObjectInformationW>("GetUserObjectInformationW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_GetUserObjectInformationA>("GetUserObjectInformationA", 0, 20),
    // BOOL SetUserObjectInformation{A,W}(HANDLE, int, PVOID, DWORD)
    row<User32ExtManager, &User32ExtManager::impl_SetUserObjectInformationW>("SetUserObjectInformationW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_SetUserObjectInformationA>("SetUserObjectInformationA", 0, 16),
    // BOOL SetProcessDefaultLayout(DWORD) / GetProcessDefaultLayout(DWORD*)
    row<User32ExtManager, &User32ExtManager::impl_SetProcessDefaultLayout>("SetProcessDefaultLayout", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetProcessDefaultLayout>("GetProcessDefaultLayout", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_MonitorFromPoint>("MonitorFromPoint", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_MonitorFromRect>("MonitorFromRect", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_MonitorFromWindow>("MonitorFromWindow", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_EnumDisplayMonitors>("EnumDisplayMonitors", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_EnumDisplayDevicesW>("EnumDisplayDevicesW", 0, 16),
    row<User32ExtManager, user32_GetMonitorInfoA>("GetMonitorInfoA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_RedrawWindow>("RedrawWindow", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_SetDlgItemInt>("SetDlgItemInt", 0, 16),
    // ----- Menu check/load, mouse capture, WinHelp and accelerator exports
    //       (first registered for Minesweeper and the other classic games) -----
    row<User32ExtManager, &User32ExtManager::impl_CheckMenuItem>("CheckMenuItem", 0, 12),
    // Learn: CheckMenuRadioItem(hmenu, first, last, check, flags) -- 5 args.
    row<User32ExtManager, user32_CheckMenuRadioItem>("CheckMenuRadioItem", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_SetMenu>("SetMenu", 0, 8),
    row<User32ExtManager, user32_LoadMenuW>("LoadMenuW", 0, 8),
    // LoadMenuA -- identical to LoadMenuW for the MAKEINTRESOURCE form, which is
    // the only one the RT_MENU lookup resolves. Without this entry the import
    // resolves to the missing-export stub, whose 0xFFFFFFFF return reaches
    // CreateWindowEx as the window's HMENU.
    row<User32ExtManager, &User32ExtManager::impl_LoadMenuA>("LoadMenuA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_ReleaseCapture>("ReleaseCapture", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_SetCapture>("SetCapture", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_WinHelpW>("WinHelpW", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuItemRect>("GetMenuItemRect", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_TranslateAcceleratorW>("TranslateAcceleratorA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_TranslateAcceleratorW>("TranslateAcceleratorW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_LoadAcceleratorsA>("LoadAcceleratorsA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_LoadAcceleratorsW>("LoadAcceleratorsW", 0, 8),
};

}  // namespace

void add_user32_ext_exports_window_objects(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kWindowObjectsExports, mgr);
}

} // namespace vitreo::winapi::user32
