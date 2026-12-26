// SPDX-License-Identifier: LGPL-2.1-only

/// @file hard_link.cpp
/// @brief CreateHardLinkA/W.
///
/// Creates a second directory entry for an existing file through the capsule
/// VFS. A file-management contract; it lives in process/ only because the
/// file it was cut from did.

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

void Kernel32ExtManager::create_hard_link_impl(Marshaler& m, bool wide) {
    // Microsoft Learn: lpFileName names the new directory entry,
    // lpExistingFileName names an existing file, and lpSecurityAttributes is
    // reserved and must be NULL.
    if (m.arg_ptr(0) == 0 || m.arg_ptr(1) == 0 || m.arg_ptr(2) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    auto new_name = wide ? m.read_wide_string(m.arg_ptr(0))
                         : m.read_ansi_string(m.arg_ptr(0));
    auto existing_name = wide ? m.read_wide_string(m.arg_ptr(1))
                              : m.read_ansi_string(m.arg_ptr(1));
    if (new_name.is_err() || existing_name.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }

    auto result = m_vfs.create_hard_link(new_name.value(), existing_name.value());
    if (result.is_err()) {
        // An existing lpFileName is ERROR_ALREADY_EXISTS here, not the
        // ERROR_FILE_EXISTS of CreateFile (link_relative_probe hard_exists).
        set_last_error(result.error() == capsule::VfsError::PathAlreadyExists
                           ? error_codes::ERROR_ALREADY_EXISTS
                           : vfs_error_to_win32(result.error()));
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

void Kernel32ExtManager::impl_CreateHardLinkA(Marshaler& m) {
    create_hard_link_impl(m, false);
}

void Kernel32ExtManager::impl_CreateHardLinkW(Marshaler& m) {
    create_hard_link_impl(m, true);
}

} // namespace vitreo::winapi::kernel32
