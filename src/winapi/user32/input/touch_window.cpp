// SPDX-License-Identifier: LGPL-2.1-only

/// @file touch_window.cpp
/// @brief Touch-window registration: RegisterTouchWindow, UnregisterTouchWindow,
///        IsTouchWindow and GetTouchInputInfo.
///
/// Which windows asked for WM_TOUCH, with the access rule the three
/// registration calls share.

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

// ---- Touch input -------------------------------------------------------
//
// Learn: https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-registertouchwindow
// Registration is a per-window flag and succeeds on machines with no
// digitizer; IsTouchWindow reports that flag. Because no digitizer exists,
// no WM_TOUCH is ever posted, so GetTouchInputInfo can only be reached with a
// handle that was never issued -- ERROR_INVALID_HANDLE, as on Windows.
bool User32ExtManager::touch_window_access(u32 hwnd, bool require_owner,
                                          const char* api_name) {
    const auto owner = m_hwnd_mgr.owner_thread_id(static_cast<windowing::HWND>(hwnd));
    if (!m_hwnd_mgr.is_valid(static_cast<windowing::HWND>(hwnd))) {
        if (ipc::hwnd_registry_lookup(hwnd)) {
            if (require_owner) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
            } else {
                static std::atomic<bool> logged{false};
                if (!logged.exchange(true))
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!IsTouchWindow: peer registration state\n");
                set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            }
        } else {
            set_last_error(error_codes::ERROR_INVALID_WINDOW_HANDLE);
        }
        return false;
    }
    if (require_owner &&
        (hwnd == windowing::HWND_DESKTOP || !owner ||
         *owner != ThreadManager::get_current_thread_id_static())) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        return false;
    }
    {
        std::lock_guard lock(m_user_object_mutex);
        // The current desktop model does not associate HWNDs with nondefault
        // desktops. Refuse that case rather than fabricate desktop permission.
        if (m_thread_desktop != kDefaultDesktopHandle) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!%s: nondefault desktop association\n", api_name);
            set_last_error(error_codes::ERROR_NOT_SUPPORTED);
            return false;
        }
    }
    return true;
}

void User32ExtManager::impl_RegisterTouchWindow(Marshaler& m) {
    const auto hwnd = static_cast<u32>(m.arg(0));
    const u32 flags = static_cast<u32>(m.arg(1));
    if (!touch_window_access(hwnd, true, "RegisterTouchWindow")) {
        m.set_return(0u);
        return;
    }
    // TWF_FINETOUCH | TWF_WANTPALM only (s2msg_input_probe
    // registertouchwindow_bad_flags: FALSE / ERROR_INVALID_FLAGS).
    if ((flags & ~0x3u) != 0) {
        set_last_error(error_codes::ERROR_INVALID_FLAGS);
        m.set_return(0u);
        return;
    }
    {
        std::lock_guard lock(m_window_state_mutex);
        m_touch_windows[hwnd] = flags;
    }
    m.set_return(1u);
}

void User32ExtManager::impl_UnregisterTouchWindow(Marshaler& m) {
    const auto hwnd = static_cast<u32>(m.arg(0));
    if (!touch_window_access(hwnd, true, "UnregisterTouchWindow")) {
        m.set_return(0u);
        return;
    }
    {
        std::lock_guard lock(m_window_state_mutex);
        m_touch_windows.erase(hwnd);
    }
    m.set_return(1u);
}

void User32ExtManager::impl_IsTouchWindow(Marshaler& m) {
    const auto hwnd = static_cast<u32>(m.arg(0));
    const GuestAddr flags_out = m.arg_ptr(1);
    if (!touch_window_access(hwnd, false, "IsTouchWindow")) {
        m.set_return(0u);
        return;
    }
    std::optional<u32> flags;
    {
        std::lock_guard lock(m_window_state_mutex);
        if (const auto it = m_touch_windows.find(hwnd); it != m_touch_windows.end())
            flags = it->second;
    }
    if (flags && flags_out != 0 && m.write_u32(flags_out, *flags).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    m.set_return(flags ? 1u : 0u);
}

void User32ExtManager::impl_GetTouchInputInfo(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg(2); (void)m.arg(3);
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0u);
}

} // namespace vitreo::winapi::user32
