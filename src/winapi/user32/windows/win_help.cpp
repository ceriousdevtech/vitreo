// SPDX-License-Identifier: LGPL-2.1-only

/// @file win_help.cpp
/// @brief WinHelpA / WinHelpW.
///
/// No Windows Help engine exists (Windows 10/11 ship none either). HELP_QUIT
/// has nothing to close and succeeds; every other command fails.

#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/user32_internal.hpp"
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

namespace {

// BOOL WinHelp(HWND hWndMain, LPCTSTR lpszHelp, UINT uCommand, ULONG_PTR dwData)
// https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-winhelpw
void win_help(Marshaler& m, const char* api, std::atomic_flag& reported) {
    constexpr u32 kHelpQuit = 0x0002;
    const u32 command = m.arg32(2);
    if (command == kHelpQuit) {
        // Measured: WinHelpW(NULL, "x.hlp", HELP_QUIT, 0) returns TRUE
        // (last_error_on_success_user_probe.expected, x86 and x64). The
        // oracle's last error, 0x5B3 (ERROR_REQUIRES_INTERACTIVE_WINDOWSTATION),
        // comes from its non-interactive window station, so it is left
        // untouched here: needs an oracle row from an interactive session.
        m.set_return(1u);
        return;
    }
    // Windows 10/11 start a winhlp32.exe that only explains the engine is
    // gone; its return and last error need an oracle row.
    if (!reported.test_and_set()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED user32!%s: uCommand 0x%x "
                             "(no Windows Help engine)\n", api, command);
    }
    set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    m.set_return(0u);
}

}  // namespace

void User32ExtManager::impl_WinHelpW(Marshaler& m) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    win_help(m, "WinHelpW", reported);
}

void User32ExtManager::impl_WinHelpA(Marshaler& m) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    win_help(m, "WinHelpA", reported);
}

} // namespace vitreo::winapi::user32
