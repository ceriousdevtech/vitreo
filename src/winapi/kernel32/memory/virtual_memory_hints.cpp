// SPDX-License-Identifier: LGPL-2.1-only

/// @file virtual_memory_hints.cpp
/// @brief DiscardVirtualMemory and PrefetchVirtualMemory.
///
/// The two memoryapi.h calls that hint at page contents: discarding the
/// contents of a committed range, and prefetching ranges, which is accepted
/// and does nothing.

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

void Kernel32ExtManager::impl_DiscardVirtualMemory(Marshaler& m) {
    const u64 address = m.arg_ptr(0);
    const u64 size = m.arg(1);
    bool success = m_virtual_memory_manager != nullptr &&
                   m_virtual_memory_manager->discard_virtual_memory(
                       address, size);
    if (!success && m_file_mapping_manager != nullptr) {
        success = m_file_mapping_manager->discard_virtual_memory(
                      static_cast<GuestAddr>(address), size) ==
                  ViewDiscardResult::Success;
    }
    if (!success) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    m.set_return(error_codes::ERROR_SUCCESS);
}
void Kernel32ExtManager::impl_PrefetchVirtualMemory(Marshaler& m) {
    (void)m.arg(0); (void)m.arg(1); (void)m.arg_ptr(2); (void)m.arg(3);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
