// SPDX-License-Identifier: LGPL-2.1-only

/// @file class_name.cpp
/// @brief Window class names: GetClassNameW and RealGetWindowClassA/W.
///
/// The class name a window reports, with the reader the ANSI and Unicode
/// forms share. GetClassNameA is in class_charset.cpp.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/user32_errors.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline user32 {

std::wstring User32ExtManager::window_class_name(windowing::HWND hwnd,
                                                 const windowing::WindowData& win) {
    // The desktop window's class is the system class "#32769" (Learn: About
    // Window Classes; measured getclassnamew_desktop).
    if (hwnd == windowing::HWND_DESKTOP) return L"#32769";
    if (const WindowClassData* cls = window_class(win)) return cls->class_name;
    if (!win.class_name.empty()) return win.class_name;
    if (win.is_dialog) return L"#32770";
    return {};
}

void User32ExtManager::get_class_name(Marshaler& m, bool ansi) {
    // int GetClassName(HWND, LPTSTR lpClassName, int nMaxCount): the number
    // of characters copied, excluding the NUL (Learn). Measured
    // (s1win_api_probe getclassname*): the name is truncated to
    // nMaxCount - 1 characters plus NUL; nMaxCount <= 1 fails with
    // ERROR_INSUFFICIENT_BUFFER and leaves the buffer untouched.
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const i32 max_count = static_cast<i32>(m.arg(2));
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    std::wstring name;
    if (win) {
        name = window_class_name(hwnd, *win);
    } else if (const auto identity = ipc::hwnd_registry_identity(static_cast<u32>(hwnd))) {
        // Another process's window: the class name its owner published
        // (cross_process_find_window_probe "Class").
        name = utf8_to_wstring(identity->class_name);
    } else {
        set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        m.set_return(0u);
        return;
    }
    if (max_count <= 1 || buffer == 0) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0u);
        return;
    }
    const i32 copy = std::min(static_cast<i32>(name.size()), max_count - 1);
    for (i32 i = 0; i < copy; ++i) {
        const wchar_t ch = name[static_cast<usize>(i)];
        if (ansi) {
            (void)m.write_u8(buffer + static_cast<u32>(i),
                             static_cast<u8>(ch < 0x80 ? ch : L'?'));
        } else {
            (void)m.write_u16(buffer + static_cast<u32>(i * 2), static_cast<u16>(ch));
        }
    }
    if (ansi) (void)m.write_u8(buffer + static_cast<u32>(copy), 0);
    else (void)m.write_u16(buffer + static_cast<u32>(copy * 2), 0);
    VITREO_TRACE("[u32ext] GetClassName%c hwnd=0x%x -> %d '%ls'\n",
                 ansi ? 'A' : 'W', hwnd, copy, name.c_str());
    m.set_return(static_cast<u32>(copy));
}

void User32ExtManager::impl_GetClassNameW(Marshaler& m) { get_class_name(m, false); }

// UINT RealGetWindowClassW(HWND hwnd, PWSTR pszType, UINT cchType)
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-realgetwindowclassw
// Retrieves the *base* class of a window -- the real class behind any
// superclassing an application layered on top. Vitreo's class manager records
// the registered class directly and never superclasses, so the base class and
// the class name are the same string.
void User32ExtManager::impl_RealGetWindowClassW(Marshaler& m) {
    impl_GetClassNameW(m);
}

void User32ExtManager::impl_RealGetWindowClassA(Marshaler& m) {
    impl_GetClassNameA(m);
}

} // namespace vitreo::winapi::user32
