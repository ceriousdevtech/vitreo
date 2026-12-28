// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_input_menu_scroll.cpp
/// @brief user32 extended export table, slice "input_menu_scroll".
///
/// Scroll, menu, keyboard, and accelerator exports.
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
#include "winapi/core/export_table.hpp"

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

// FindWindowA/W(lpClassName, lpWindowName) → HWND. See
// User32ExtManager::find_window_impl for the contract. Both A and W
// forms are exported.
void user32_FindWindowA(Marshaler& m, User32ExtManager& mgr) { mgr.find_window_impl(m, /*ex=*/false, /*ansi=*/true); }
void user32_FindWindowW(Marshaler& m, User32ExtManager& mgr) { mgr.find_window_impl(m, /*ex=*/false, /*ansi=*/false); }

// GetCursorPos(lpPoint) → BOOL -- delegate to NSEvent mouseLocation.
// GetPhysicalCursorPos is the same point: no process is DPI-scaled, so
// physical and logical coordinates coincide (LogicalToPhysicalPoint is
// the identity).
void user32_GetCursorPos(Marshaler& m, User32ExtManager& mgr) {
            // getcursorpos_null: FALSE / ERROR_NOACCESS.
            if (m.arg_ptr(0) == 0) { set_last_error(error_codes::ERROR_NOACCESS); m.set_return(0); return; }
            auto pt = m.arg_ptr(0);
            i32 x = 0;
            i32 y = 0;
            mgr.cursor_host().get_native_cursor_pos(x, y);
            (void)mgr.memory().write_u32(pt, static_cast<u32>(x));
            (void)mgr.memory().write_u32(pt + 4, static_cast<u32>(y));
            static const bool input_diag_on = std::getenv("VITREO_INPUT_DIAG") != nullptr;
            if (input_diag_on) {
                std::fprintf(stderr, "[input] GetCursorPos -> (%d,%d)\n", x, y);
            }
            m.set_return(1u); // TRUE
}

// UINT MapVirtualKeyA(UINT uCode, UINT uMapType)
// An invalid uMapType fails with ERROR_INVALID_PARAMETER
// (s2msg_input_probe mapvk_type5 / mapvk_type7).
//
// UINT MapVirtualKeyExA(UINT uCode, UINT uMapType, HKL dwhkl)
//
// Vitreo exposes exactly one layout, so the HKL selects nothing; it is
// still read so that a guest passing garbage sees no difference from
// Windows, which ignores an unknown HKL for the active layout.
void user32_MapVirtualKeyA(Marshaler& m) {
        u32 result = 0;
        if (!kbd_us::map_virtual_key(static_cast<u32>(m.arg(0)),
                                     static_cast<u32>(m.arg(1)), result)) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        }
        m.set_return(result);
}

// MessageBeep(uType) → BOOL
void user32_MessageBeep(Marshaler& m, User32ExtManager& mgr) {
            auto uType = static_cast<u32>(m.arg(0));
            VITREO_TRACE("[user32_ext] MessageBeep(type=0x%x) stub\n", uType);
            (void)mgr;
            m.set_return(1u); // TRUE -- no-op
}

// Exports whose null window fails before the manager is reached.
void user32_EnableScrollBar(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_EnableScrollBar(m);
}

void user32_ScrollWindow(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_ScrollWindow(m);
}

void user32_SetScrollRange(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_SetScrollRange(m);
}

void user32_GetScrollRange(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_GetScrollRange(m);
}

void user32_ShowScrollBar(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_ShowScrollBar(m);
}

void user32_GetScrollInfo(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_GetScrollInfo(m);
}

void user32_ShowOwnedPopups(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_ShowOwnedPopups(m);
}

// int GetKeyboardType(int nTypeFlag) -- report the IBM enhanced 101/102-key
// keyboard (type 4), which is what the Cocoa key mapping models.
void user32_GetKeyboardType(Marshaler& m) {
            switch (static_cast<u32>(m.arg(0))) {
                case 0:  m.set_return(4u);  break; // keyboard type
                case 1:  m.set_return(0u);  break; // OEM subtype
                case 2:  m.set_return(12u); break; // function keys
                default:
                    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                    m.set_return(0u);
                    break;
            }
}

void user32_DestroyAcceleratorTable(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_ACCEL_HANDLE); m.set_return(0); return; }
        mgr.impl_DestroyAcceleratorTable(m);
}

// FindWindow, scroll, menu, keyboard, and accelerator exports, in
// registration order.
constexpr ExportRow<User32ExtManager> kInputMenuScrollExports[] = {
    row<User32ExtManager, &User32ExtManager::impl_RegisterWindowMessageA>("RegisterWindowMessageA", 0, 4),
    row<User32ExtManager, user32_FindWindowA>("FindWindowA", 0, 8),
    row<User32ExtManager, user32_FindWindowW>("FindWindowW", 0, 8),
    row<User32ExtManager, user32_GetCursorPos>("GetCursorPos", 0, 4),
    row<User32ExtManager, user32_GetCursorPos>("GetPhysicalCursorPos", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_DeleteMenu>("DeleteMenu", 0, 12),
    row<User32ExtManager, user32_MapVirtualKeyA>("MapVirtualKeyA", 0, 8),
    row<User32ExtManager, user32_MapVirtualKeyA>("MapVirtualKeyExA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetKeyNameTextA>("GetKeyNameTextA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_WinHelpA>("WinHelpA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_ChangeDisplaySettingsA>("ChangeDisplaySettingsA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_DialogBoxIndirectParamA>("DialogBoxIndirectParamA", 0, 20),
    row<User32ExtManager, user32_MessageBeep>("MessageBeep", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetActiveWindow>("GetActiveWindow", 0, 0),

    // --- Scroll APIs ---
    row<User32ExtManager, user32_EnableScrollBar>("EnableScrollBar", 0, 12),
    row<User32ExtManager, user32_ScrollWindow>("ScrollWindow", 0, 20),
    row<User32ExtManager, user32_SetScrollRange>("SetScrollRange", 0, 20),
    row<User32ExtManager, user32_GetScrollRange>("GetScrollRange", 0, 16),
    row<User32ExtManager, user32_ShowScrollBar>("ShowScrollBar", 0, 12),
    row<User32ExtManager, user32_GetScrollInfo>("GetScrollInfo", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetScrollInfo>("SetScrollInfo", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_GetScrollPos>("GetScrollPos", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_SetScrollPos>("SetScrollPos", 0, 16),

    // --- Menu APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetMenuDefaultItem>("GetMenuDefaultItem", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_SetMenuDefaultItem>("SetMenuDefaultItem", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_IsMenu>("IsMenu", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_InsertMenuItemW>("InsertMenuItemW", 0, 16),
    // InsertMenuItemA -- the shared body does not read MENUITEMINFO.dwTypeData,
    // so it is charset-neutral.
    row<User32ExtManager, &User32ExtManager::impl_InsertMenuItemA>("InsertMenuItemA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_DestroyMenu>("DestroyMenu", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuItemInfoW>("GetMenuItemInfoW", 0, 16),
    // GetMenuItemInfoA -- the shared body does not write MENUITEMINFO.dwTypeData,
    // so it is charset-neutral.
    row<User32ExtManager, &User32ExtManager::impl_GetMenuItemInfoA>("GetMenuItemInfoA", 0, 16),
    row<User32ExtManager, user32_ShowOwnedPopups>("ShowOwnedPopups", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuState>("GetMenuState", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuStringW>("GetMenuStringW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuItemID>("GetMenuItemID", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_InsertMenuW>("InsertMenuW", 0, 20),
    // InsertMenuA -- same arity/contract as W; packed executables resolve this by name.
    row<User32ExtManager, &User32ExtManager::impl_InsertMenuA>("InsertMenuA", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuItemCount>("GetMenuItemCount", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetMenuItemBitmaps>("SetMenuItemBitmaps", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuCheckMarkDimensions>("GetMenuCheckMarkDimensions", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_CreateMenu>("CreateMenu", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_ModifyMenuA>("ModifyMenuA", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_ModifyMenuW>("ModifyMenuW", 0, 20),
    row<User32ExtManager, &User32ExtManager::impl_RemoveMenu>("RemoveMenu", 0, 12),

    // --- Keyboard/Input APIs ---
    row<User32ExtManager, &User32ExtManager::impl_GetKeyboardState>("GetKeyboardState", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_SetKeyboardState>("SetKeyboardState", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_GetKeyboardLayout>("GetKeyboardLayout", 0, 4),
    row<User32ExtManager, user32_GetKeyboardType>("GetKeyboardType", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_ToUnicodeEx>("ToUnicodeEx", 0, 28),
    row<User32ExtManager, &User32ExtManager::impl_MapVirtualKeyW>("MapVirtualKeyW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_GetKeyNameTextW>("GetKeyNameTextW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetAsyncKeyState>("GetAsyncKeyState", 0, 4),
    row<User32ExtManager, &User32ExtManager::impl_MapVirtualKeyExW>("MapVirtualKeyExW", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetFocus>("GetFocus", 0, 0),

    // --- Accelerator Table APIs ---
    row<User32ExtManager, &User32ExtManager::impl_CreateAcceleratorTableW>("CreateAcceleratorTableA", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CreateAcceleratorTableW>("CreateAcceleratorTableW", 0, 8),
    row<User32ExtManager, &User32ExtManager::impl_CopyAcceleratorTableW>("CopyAcceleratorTableA", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_CopyAcceleratorTableW>("CopyAcceleratorTableW", 0, 12),
    row<User32ExtManager, user32_DestroyAcceleratorTable>("DestroyAcceleratorTable", 0, 4),
};

// Clipboard queries, ScrollWindowEx, scroll-bar and menu-bar geometry,
// CreateIcon, CharPrevExA and mouse_event (stdcall bytes from winuser.h).
constexpr ExportRow<User32ExtManager> kWineStaplesExports[] = {
    row<User32ExtManager, &User32ExtManager::impl_GetClipboardOwner>("GetClipboardOwner", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_GetClipboardViewer>("GetClipboardViewer", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_GetOpenClipboardWindow>("GetOpenClipboardWindow", 0, 0),
    row<User32ExtManager, &User32ExtManager::impl_ScrollWindowEx>("ScrollWindowEx", 0, 32),
    row<User32ExtManager, &User32ExtManager::impl_GetScrollBarInfo>("GetScrollBarInfo", 0, 12),
    row<User32ExtManager, &User32ExtManager::impl_GetMenuBarInfo>("GetMenuBarInfo", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_CreateIcon>("CreateIcon", 0, 28),
    row<User32ExtManager, &User32ExtManager::impl_CharPrevExA>("CharPrevExA", 0, 16),
    row<User32ExtManager, &User32ExtManager::impl_mouse_event>("mouse_event", 0, 20),
};

}  // namespace

void add_user32_ext_exports_input_menu_scroll(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kInputMenuScrollExports, mgr);
    append_rows(exports, kWineStaplesExports, mgr);
}

} // namespace vitreo::winapi::user32
