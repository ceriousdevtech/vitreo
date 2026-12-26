// SPDX-License-Identifier: LGPL-2.1-only

/// @file power_status.cpp
/// @brief SetThreadExecutionState and GetSystemPowerStatus.
///
/// The power exports of kernel32: the execution-state request, which echoes
/// the caller's state, and the SYSTEM_POWER_STATUS query, which reports AC
/// power with no battery.

#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/kernel32/filesystem/directory_changes.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/loader/module_internal.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/console/console.hpp"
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
#include <span>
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

void Kernel32ExtManager::impl_SetThreadExecutionState(Marshaler& m) {
    // Echo "previous state" -- caller's request value is acceptable.
    m.set_return(m.arg(0));
}

void Kernel32ExtManager::impl_GetSystemPowerStatus(Marshaler& m) {
    GuestAddr ps = m.arg_ptr(0);
    if (ps == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    (void)m_memory.write_u8(ps + 0, 1);    // ACLineStatus = AC online
    (void)m_memory.write_u8(ps + 1, 128);  // BatteryFlag = no battery
    (void)m_memory.write_u8(ps + 2, 255);  // BatteryLifePercent = unknown
    (void)m_memory.write_u8(ps + 3, 0);    // SystemStatusFlag / Reserved1
    (void)m_memory.write_u32(ps + 4, 0xFFFFFFFFu); // BatteryLifeTime
    (void)m_memory.write_u32(ps + 8, 0xFFFFFFFFu); // BatteryFullLifeTime
    m.set_return(1u);
}

} // namespace vitreo::winapi::kernel32
