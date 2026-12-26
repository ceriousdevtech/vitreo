// SPDX-License-Identifier: LGPL-2.1-only

/// @file console_alloc.cpp
/// @brief Console attachment: AllocConsole, AttachConsole, FreeConsole, GetConsoleWindow, GetConsoleDisplayMode.
///
/// FreeConsole detaches the process's console and clears its control
/// handlers; because Vitreo creates no console window GetConsoleWindow
/// returns NULL and AttachConsole has no other process's console to join.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <random>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// ---- Group B: Console ----
void Kernel32ExtManager::impl_AllocConsole(Marshaler& m) { m.set_return(1); }
void Kernel32ExtManager::impl_FreeConsole(Marshaler& m) {
    // BOOL FreeConsole(void)
    // Learn + process_contract_probe.expected "console state": always succeeds;
    // when a console was attached, detaches it (console APIs then fail with
    // ERROR_INVALID_HANDLE) and resets the control-handler table. First
    // detach leaves last error ERROR_INVALID_HANDLE (measured); already
    // detached leaves last error untouched.
    if (m_console_manager == nullptr) {
        m.set_return(1u);
        return;
    }
    const bool was_attached = m_console_manager->is_attached();
    m_console_manager->detach();
    m_console_manager->clear_ctrl_handlers();
    if (was_attached) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
    }
    m.set_return(1u);
}
// GetConsoleWindow returns the HWND of the console window owned by the calling
// process, or NULL when the process has no console. Vitreo never creates a
// console *window* (console output is routed to the host terminal), so NULL is
// the right and Windows-correct answer. Callers use this to decide whether to
// hide/own a console; the generic missing-export stub's 0xFFFFFFFF is a bogus
// HWND that they then pass to ShowWindow/GetWindowThreadProcessId.
void Kernel32ExtManager::impl_GetConsoleWindow(Marshaler& m) {
    VITREO_TRACE("[k32ext] GetConsoleWindow() -> NULL (no console window)\n");
    m.set_return(0u);
}

void Kernel32ExtManager::impl_GetConsoleDisplayMode(Marshaler& m) {
    GuestAddr p = m.arg_ptr(0);
    if (p) (void)m.write_u32(p, 0);
    m.set_return(1);
}


void Kernel32ExtManager::impl_AttachConsole(Marshaler& m) {
    (void)m.arg(0);
    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0u);
}

} // namespace vitreo::winapi::kernel32
