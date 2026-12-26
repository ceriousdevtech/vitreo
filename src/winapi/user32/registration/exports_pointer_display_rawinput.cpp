// SPDX-License-Identifier: LGPL-2.1-only

/// @file exports_pointer_display_rawinput.cpp
/// @brief user32 extended export table, slice "pointer_display_rawinput".
///
/// Pointer info, display settings, WinEvent hooks, raw input and character-translation entries.
///
/// One contiguous run of the former create_user32_ext_thunks body, moved
/// verbatim; user32_ext_registration.cpp calls the slices in registration
/// order.

#include "winapi/user32/registration/registration_parts.hpp"

#include "winapi/core/export_table.hpp"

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

void user32_GetPointerInfo(Marshaler& m) {
            // The mouse is pointer id 1; its POINTER_INFO is the one recorded
            // for the calling thread's most recently retrieved pointer
            // message. Before any, and for any other id, ERROR_INVALID_PARAMETER
            // (measured).
            const u32 pointer_id = static_cast<u32>(m.arg(0));
            const GuestAddr out = m.arg_ptr(1);
            mouse_in_pointer::PointerInfo info{};
            const u32 error = mouse_in_pointer::pointer_info(
                ThreadManager::get_current_thread_id_static(), pointer_id, info);
            if (error != 0) {
                set_last_error(error);
                m.set_return(0u);
                return;
            }
            if (out == 0) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0u);
                return;
            }
            const auto image =
                mouse_in_pointer::pointer_info_image(info, m.cpu_is_64bit());
            std::array<u8, 88> image32{};
            std::memcpy(image32.data(), image.bytes.data(), image32.size());
            const bool written = image.size == image.bytes.size()
                ? m.write_struct(out, image.bytes).is_ok()
                : m.write_struct(out, image32).is_ok();
            if (!written) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0u);
                return;
            }
            m.set_return(1u);
}

void user32_EnableMouseInPointer(Marshaler& m) {
            const auto result = mouse_in_pointer::enable(m.arg(0));
            if (!result.ok) set_last_error(result.error);
            m.set_return(result.ok ? 1u : 0u);
}

void user32_IsMouseInPointerEnabled(Marshaler& m) {
            m.set_return(mouse_in_pointer::enabled() ? 1u : 0u);
}

void user32_AttachThreadInput(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_AttachThreadInput(m); }

void user32_SetMenuItemInfoW(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_SetMenuItemInfoW(m); }

// impl_RegisterDeviceNotificationW has a defaulted `bool ansi` parameter, so
// it is not a row shape; this calls it with the default, as the lambda did.
void user32_RegisterDeviceNotificationW(Marshaler& m, User32ExtManager& mgr) {
    mgr.impl_RegisterDeviceNotificationW(m);
}

void user32_CloseDesktop(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_CloseDesktop(m); }

void user32_CreateIconFromResourceEx(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { m.set_return(0); return; }
        mgr.impl_CreateIconFromResourceEx(m); }

void user32_RegisterRawInputDevices(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
        mgr.impl_RegisterRawInputDevices(m); }

void user32_GetRawInputDeviceInfoA(Marshaler& m, User32ExtManager& mgr) {
            if (m.arg(3) == 0) { set_last_error(error_codes::ERROR_NOACCESS); m.set_return(0xFFFFFFFFu); return; }
            mgr.impl_GetRawInputDeviceInfoA(m);
}

// BOOL LogicalToPhysicalPoint(HWND, LPPOINT) / PhysicalToLogicalPoint:
// identity under Vitreo DPI (no process is scaled). Measured
// (physical_cursor_probe, x86 = x64): a NULL or unknown window is FALSE /
// ERROR_INVALID_WINDOW_HANDLE with the point untouched; a window succeeds
// with the last error untouched.
void user32_point_conversion(Marshaler& m, User32ExtManager& mgr) {
        const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
        const GuestAddr pt = m.arg_ptr(1);
        if (hwnd == 0 ||
            (hwnd != windowing::HWND_DESKTOP && !mgr.window_exists(hwnd))) {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
            m.set_return(0);
            return;
        }
        if (pt == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        m.set_return(1);
}

// BOOL SetWindowCompositionAttribute(HWND, WINDOWCOMPOSITIONATTRIBDATA*)
// Undocumented: no attribute's effect has been measured on winoracle yet,
// so every attribute fails loudly (named once per attribute: the
// WINDOWCOMPOSITIONATTRIBDATA's first DWORD).
void user32_SetWindowCompositionAttribute(Marshaler& m) {
            const GuestAddr data = m.arg_ptr(1);
            const u32 attrib = data != 0 ? m.read_u32(data).value_or(0xFFFFFFFFu) : 0xFFFFFFFFu;
            static std::mutex mutex;
            static std::set<u32> reported;
            {
                std::lock_guard lock(mutex);
                if (reported.insert(attrib).second) {
                    std::fprintf(stderr,
                        "[vitreo] UNIMPLEMENTED user32!SetWindowCompositionAttribute: attribute %u\n", attrib);
                }
            }
            set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            m.set_return(0);
}

// Pointer device APIs (Win8+): export present for GetProcAddress; body refuses.
void user32_GetPointerDeviceRects(Marshaler& m) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED user32!GetPointerDeviceRects\n");
            }
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            m.set_return(0);
}

void user32_GetPointerPenInfoHistory(Marshaler& m) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED user32!GetPointerPenInfoHistory\n");
            }
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            m.set_return(0);
}

void user32_GetPointerTouchInfo(Marshaler& m) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED user32!GetPointerTouchInfo\n");
            }
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            m.set_return(0);
}

void user32_GetPointerTouchInfoHistory(Marshaler& m) {
            static std::atomic_flag reported = ATOMIC_FLAG_INIT;
            if (!reported.test_and_set()) {
                std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED user32!GetPointerTouchInfoHistory\n");
            }
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            m.set_return(0);
}

void user32_IsWindowUnicode(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_IsWindowUnicode(m); }

void user32_GetWindowInfo(Marshaler& m, User32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE); m.set_return(0); return; }
        mgr.impl_GetWindowInfo(m); }

using Mgr = User32ExtManager;

constexpr ExportRow<Mgr> kPointerDisplayRawInputExports[] = {
    // ===== Additional Win32 stubs =====
    row<Mgr, &Mgr::impl_TrackMouseEvent>("TrackMouseEvent", 0, 4),
    row<Mgr, user32_GetPointerInfo>("GetPointerInfo", 0, 8),
    row<Mgr, user32_EnableMouseInPointer>("EnableMouseInPointer", 0, 4),
    row<Mgr, user32_IsMouseInPointerEnabled>("IsMouseInPointerEnabled", 0, 0),
    row<Mgr, user32_AttachThreadInput>("AttachThreadInput", 0, 12),
    // NULL frees the cursor ("ClipCursor(NULL)=1").
    row<Mgr, &Mgr::impl_ClipCursor>("ClipCursor", 0, 4),
    // NULL: FALSE, error untouched ("GetClipCursor(NULL)=0 err=57005").
    row<Mgr, &Mgr::impl_GetClipCursor>("GetClipCursor", 0, 4),
    // SendNotifyMessageA/W: make_message_send_exports (message_send.cpp).
    row<Mgr, user32_SetMenuItemInfoW>("SetMenuItemInfoW", 0, 16),
    row<Mgr, &Mgr::impl_SetMenuItemInfoA>("SetMenuItemInfoA", 0, 16),
    row<Mgr, &Mgr::impl_GetMenuStringA>("GetMenuStringA", 0, 20),
    row<Mgr, user32_RegisterDeviceNotificationW>("RegisterDeviceNotificationW", 0, 12),
    row<Mgr, &Mgr::impl_UnregisterDeviceNotification>("UnregisterDeviceNotification", 0, 4),
    row<Mgr, &Mgr::impl_RegisterPowerSettingNotification>("RegisterPowerSettingNotification", 0, 12),
    row<Mgr, &Mgr::impl_UnregisterPowerSettingNotification>("UnregisterPowerSettingNotification", 0, 4),
    row<Mgr, &Mgr::impl_RegisterSuspendResumeNotification>("RegisterSuspendResumeNotification", 0, 8),
    row<Mgr, &Mgr::impl_UnregisterSuspendResumeNotification>("UnregisterSuspendResumeNotification", 0, 4),
    row<Mgr, &Mgr::impl_SetWinEventHook>("SetWinEventHook", 0, 28),
    row<Mgr, &Mgr::impl_UnhookWinEvent>("UnhookWinEvent", 0, 4),
    row<Mgr, &Mgr::impl_FlashWindowEx>("FlashWindowEx", 0, 4),
    row<Mgr, &Mgr::impl_OpenInputDesktop>("OpenInputDesktop", 0, 12),
    row<Mgr, &Mgr::impl_OpenDesktopA>("OpenDesktopA", 0, 16),
    row<Mgr, &Mgr::impl_OpenDesktopW>("OpenDesktopW", 0, 16),
    row<Mgr, user32_CloseDesktop>("CloseDesktop", 0, 4),
    row<Mgr, &Mgr::impl_EnumDesktopWindows>("EnumDesktopWindows", 0, 12),
    row<Mgr, &Mgr::impl_GetShellWindow>("GetShellWindow", 0, 0),
    row<Mgr, &Mgr::impl_EnumDisplaySettingsA>("EnumDisplaySettingsA", 0, 12),
    row<Mgr, &Mgr::impl_EnumDisplaySettingsW>("EnumDisplaySettingsW", 0, 12),
    row<Mgr, &Mgr::impl_EnumDisplaySettingsExA>("EnumDisplaySettingsExA", 0, 16),
    row<Mgr, &Mgr::impl_EnumDisplaySettingsExW>("EnumDisplaySettingsExW", 0, 16),
    row<Mgr, &Mgr::impl_EnumDisplayDevicesA>("EnumDisplayDevicesA", 0, 16),
    row<Mgr, &Mgr::impl_ChangeDisplaySettingsExA>("ChangeDisplaySettingsExA", 0, 20),
    // Learn (ChangeDisplaySettingsW): the two-argument form is
    // ChangeDisplaySettingsExW with no device name and no reserved
    // parameter. Vitreo never reprograms the display, so both report
    // DISP_CHANGE_SUCCESSFUL; the parameter shapes differ but neither
    // implementation reads them.
    row<Mgr, &Mgr::impl_ChangeDisplaySettingsW>("ChangeDisplaySettingsW", 0, 8),

    row<Mgr, &Mgr::impl_ChangeDisplaySettingsExW>("ChangeDisplaySettingsExW", 0, 20),
    row<Mgr, &Mgr::impl_CreateIconFromResource>("CreateIconFromResource", 0, 16),
    row<Mgr, user32_CreateIconFromResourceEx>("CreateIconFromResourceEx", 0, 28),
    row<Mgr, &Mgr::impl_CreateIconIndirect>("CreateIconIndirect", 0, 4),
    row<Mgr, &Mgr::impl_DialogBoxIndirectParamW>("DialogBoxIndirectParamW", 0, 20),
    row<Mgr, user32_RegisterRawInputDevices>("RegisterRawInputDevices", 0, 12),
    row<Mgr, &Mgr::impl_RegisterPointerDeviceNotifications>("RegisterPointerDeviceNotifications", 0, 8),
    row<Mgr, &Mgr::impl_GetPointerDevices>("GetPointerDevices", 0, 8),
    row<Mgr, &Mgr::impl_GetRawInputDeviceList>("GetRawInputDeviceList", 0, 12),
    row<Mgr, &Mgr::impl_GetRawInputBuffer>("GetRawInputBuffer", 0, 12),
    row<Mgr, user32_GetRawInputDeviceInfoA>("GetRawInputDeviceInfoA", 0, 16),
    // UINT GetRegisteredRawInputDevices(PRAWINPUTDEVICE, PUINT, UINT)
    row<Mgr, &Mgr::impl_GetRegisteredRawInputDevices>("GetRegisteredRawInputDevices", 0, 12),
    row<Mgr, user32_point_conversion>("LogicalToPhysicalPoint", 0, 8),
    row<Mgr, user32_point_conversion>("PhysicalToLogicalPoint", 0, 8),
    row<Mgr, user32_SetWindowCompositionAttribute>("SetWindowCompositionAttribute", 0, 8),
    row<Mgr, user32_GetPointerDeviceRects>("GetPointerDeviceRects", 0, 16),
    row<Mgr, user32_GetPointerPenInfoHistory>("GetPointerPenInfoHistory", 0, 16),
    row<Mgr, user32_GetPointerTouchInfo>("GetPointerTouchInfo", 0, 8),
    row<Mgr, user32_GetPointerTouchInfoHistory>("GetPointerTouchInfoHistory", 0, 16),
    row<Mgr, &Mgr::impl_GetMessageExtraInfo>("GetMessageExtraInfo", 0, 0),
    row<Mgr, &Mgr::impl_SetMessageExtraInfo>("SetMessageExtraInfo", 0, 4),
    row<Mgr, &Mgr::impl_GetQueueStatus>("GetQueueStatus", 0, 4),
    row<Mgr, &Mgr::impl_EnumClipboardFormats>("EnumClipboardFormats", 0, 4),
    row<Mgr, &Mgr::impl_CountClipboardFormats>("CountClipboardFormats", 0, 0),
    row<Mgr, &Mgr::impl_GetUpdatedClipboardFormats>("GetUpdatedClipboardFormats", 0, 12),
    row<Mgr, &Mgr::impl_SetGestureConfig>("SetGestureConfig", 0, 20),
    row<Mgr, &Mgr::impl_GetGestureConfig>("GetGestureConfig", 0, 24),
    row<Mgr, &Mgr::impl_GetClipboardData>("GetClipboardData", 0, 4),
    row<Mgr, &Mgr::impl_GetClipboardFormatNameA>("GetClipboardFormatNameA", 0, 12),
    row<Mgr, &Mgr::impl_GetClipboardFormatNameW>("GetClipboardFormatNameW", 0, 12),
    row<Mgr, &Mgr::impl_GetClipboardSequenceNumber>("GetClipboardSequenceNumber", 0, 0),
    row<Mgr, &Mgr::impl_SendInput>("SendInput", 0, 12),
    row<Mgr, &Mgr::impl_GetCursorInfo>("GetCursorInfo", 0, 4),
    row<Mgr, user32_IsWindowUnicode>("IsWindowUnicode", 0, 4),
    row<Mgr, user32_GetWindowInfo>("GetWindowInfo", 0, 8),
    row<Mgr, &Mgr::impl_GetClassLongA>("GetClassLongA", 0, 8),
    row<Mgr, &Mgr::impl_GetClassNameA>("GetClassNameA", 0, 12),
    // Undecorated GetProcAddress("GetClassName") alias of GetClassNameA.
    row<Mgr, &Mgr::impl_GetClassNameA>("GetClassName", 0, 12),
    // WINAPI / stdcall: six 32-bit args (Microsoft Learn winuser ToUnicode).
    // A 20-byte cleanup leaves 4 bytes on the stack; the next `[esp+disp]`
    // then reads the scan code (e.g. 0x26) as a BOOL* and AVs.
    row<Mgr, &Mgr::impl_ToUnicode>("ToUnicode", 0, 24),
};

}  // namespace

void add_user32_ext_exports_pointer_display_rawinput(DllExports& exports, User32ExtManager& mgr) {
    append_rows(exports, kPointerDisplayRawInputExports, mgr);
}

} // namespace vitreo::winapi::user32
