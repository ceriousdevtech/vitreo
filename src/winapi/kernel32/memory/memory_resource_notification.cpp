// SPDX-License-Identifier: LGPL-2.1-only

/// @file memory_resource_notification.cpp
/// @brief CreateMemoryResourceNotification and QueryMemoryResourceNotification.
///
/// Low- and high-memory notification objects. The host is reported healthy:
/// the low-memory condition is never signaled and the high-memory one is.

#include "platform/host_hardware.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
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

void Kernel32ExtManager::impl_CreateMemoryResourceNotification(Marshaler& m) {
    // HANDLE CreateMemoryResourceNotification(MEMORY_RESOURCE_NOTIFICATION_TYPE)
    //   0 = LowMemoryResourceNotification, 1 = HighMemoryResourceNotification.
    // Learn: the handle is waitable. High is signaled when memory is plentiful;
    // low when memory is scarce. Vitreo models a healthy host.
    const u32 type = static_cast<u32>(m.arg(0));
    if (type > 1u) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!m_sync_manager) {
        set_last_error(error_codes::ERROR_INVALID_FUNCTION);
        m.set_return(0);
        return;
    }
    const u32 entry_error = get_last_error();
    const bool initial_signaled = (type == 1u); // HighMemory → signaled when healthy
    const Handle h = m_sync_manager->create_event(/*manual_reset=*/true,
                                                  initial_signaled, "");
    set_last_error(entry_error);
    if (h == NULL_HANDLE || h == INVALID_HANDLE) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    {
        std::lock_guard lock(m_mrn_mutex);
        m_mrn_types[h] = type;
    }
    m.set_return(h);
}

void Kernel32ExtManager::impl_QueryMemoryResourceNotification(Marshaler& m) {
    // BOOL QueryMemoryResourceNotification(HANDLE, PBOOL ResourceState)
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr state_ptr = m.arg_ptr(1);
    u32 type = 0xFFFFFFFFu;
    {
        std::lock_guard lock(m_mrn_mutex);
        auto it = m_mrn_types.find(handle);
        if (it != m_mrn_types.end()) type = it->second;
    }
    if (type > 1u || state_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    // Healthy host: low condition false, high condition true.
    const bool is_high = (type == 1u);
    (void)m.write_u32(state_ptr, is_high ? 1u : 0u);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
