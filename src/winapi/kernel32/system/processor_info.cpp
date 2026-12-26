// SPDX-License-Identifier: LGPL-2.1-only

/// @file processor_info.cpp
/// @brief Processor counts, firmware type and installed-memory exports.
///
/// GetFirmwareType, GetMaximumProcessorCount / GetActiveProcessorCount and
/// their group counts, GetPhysicallyInstalledSystemMemory and
/// GetLogicalProcessorInformation.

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

// ---- Group D: System Info ----
void Kernel32ExtManager::impl_GetFirmwareType(Marshaler& m) {
    GuestAddr p = m.arg_ptr(0);
    if (p) (void)m.write_u32(p, 2); // FirmwareTypeUefi
    m.set_return(1);
}
void Kernel32ExtManager::impl_GetMaximumProcessorCount(Marshaler& m) {
    // One group holds every processor; any other group number has none.
    const u32 group = static_cast<u32>(m.arg(0)) & 0xFFFFu;
    constexpr u32 ALL_PROCESSOR_GROUPS = 0xFFFFu;
    m.set_return(group == 0 || group == ALL_PROCESSOR_GROUPS ? processor_topology::processor_count() : 0);
}
void Kernel32ExtManager::impl_GetMaximumProcessorGroupCount(Marshaler& m) {
    m.set_return(1);
}
void Kernel32ExtManager::impl_GetActiveProcessorCount(Marshaler& m) {
    const u32 group = static_cast<u32>(m.arg(0));
    constexpr u32 ALL_PROCESSOR_GROUPS = 0xFFFFu;
    if (group != 0 && group != ALL_PROCESSOR_GROUPS) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(processor_topology::processor_count());
}
void Kernel32ExtManager::impl_GetActiveProcessorGroupCount(Marshaler& m) {
    m.set_return(1);
}
void Kernel32ExtManager::impl_GetPhysicallyInstalledSystemMemory(
    Marshaler& m) {
    const GuestAddr kilobytes_out = m.arg_ptr(0);
    if (kilobytes_out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u64 bytes = platform::host_hardware().memory.total_bytes;
    if (bytes == 0 || m.memory().write_u64(kilobytes_out, bytes / 1024).is_err()) {
        set_last_error(error_codes::ERROR_GEN_FAILURE);
        m.set_return(0);
        return;
    }
    set_last_error(error_codes::ERROR_SUCCESS);
    VITREO_TRACE(
        "[k32ext] GetPhysicallyInstalledSystemMemory -> %llu KB\n",
        static_cast<unsigned long long>(bytes / 1024));
    m.set_return(1);
}
void Kernel32ExtManager::impl_GetLogicalProcessorInformation(Marshaler& m) {
    // BOOL GetLogicalProcessorInformation(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION Buffer,
    //                                     PDWORD ReturnedLength)
    // Measured (processor_topology_probe "glpi"): a NULL or short buffer fails
    // with ERROR_INSUFFICIENT_BUFFER and the required length; success writes
    // the length and leaves the last error alone.
    const GuestAddr buffer = m.arg_ptr(0);
    const GuestAddr length_at = m.arg_ptr(1);
    if (length_at == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const auto capacity = m.read_u32(length_at);
    const std::vector<u8> records = processor_topology::logical_processor_information(m.cpu_is_64bit());
    const u32 required = static_cast<u32>(records.size());
    if (buffer == 0 || capacity.is_err() || capacity.value() < required) {
        (void)m.write_u32(length_at, required);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    if (m_memory.write_bytes(buffer, reinterpret_cast<const Byte*>(records.data()), records.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    (void)m.write_u32(length_at, required);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
