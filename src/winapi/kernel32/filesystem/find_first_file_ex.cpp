// SPDX-License-Identifier: LGPL-2.1-only

/// @file find_first_file_ex.cpp
/// @brief FindFirstFileExW and FindFirstFileExA.
///
/// Kernel32ExtManager's extended directory-search open: info level, search op
/// and flags validated as Learn states, then the same search FindFirstFile
/// starts. The A form is the W contract on a CP_ACP pattern.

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
#include "capsule/vfs/win32_full_path.hpp"
#include "capsule/vfs/path_encoding.hpp"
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
#include "winapi/kernel32/synchronization/io_event_contract.generated.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/sync/ntsync.hpp"

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::impl_FindFirstFileExW(Marshaler& m) {
    // HANDLE FindFirstFileExW(LPCWSTR lpFileName,
    //   FINDEX_INFO_LEVELS fInfoLevelId, LPVOID lpFindFileData,
    //   FINDEX_SEARCH_OPS fSearchOp, LPVOID lpSearchFilter, DWORD dwAdditionalFlags)
    //
    // INVALID_HANDLE_VALUE is (HANDLE)(LONG_PTR)-1 -- all bits set. Returning
    // only 0xFFFFFFFF to a PE32+ guest leaves RAX with a zero high dword, so
    // `hFind == INVALID_HANDLE_VALUE` is false and callers proceed to
    // FindNextFile on a non-handle.
    const u64 invalid_handle =
        m.cpu_is_64bit() ? 0xFFFFFFFFFFFFFFFFULL : 0xFFFFFFFFu;

    GuestAddr filename_ptr = m.arg_ptr(0);
    const u32 info_level = static_cast<u32>(m.arg(1));
    GuestAddr data_ptr = m.arg_ptr(2);
    const u32 search_op = static_cast<u32>(m.arg(3));
    (void)m.arg_ptr(4);  // lpSearchFilter: Windows ignores it (ex_search_filter_nonnull succeeds)
    const u32 flags = m.arg32(5);

    // Parameter contract measured on Windows 11 (files_meta_probe.expected):
    //   fInfoLevelId: FindExInfoStandard(0) / FindExInfoBasic(1), else 87.
    //   fSearchOp: NameMatch(0) and LimitToDirectories(1, an advisory Learn
    //   lets the file system ignore) run; LimitToDevices(2) -> 50
    //   ERROR_NOT_SUPPORTED; anything else -> 87.
    //   dwAdditionalFlags: CASE_SENSITIVE(1) | LARGE_FETCH(2) |
    //   ON_DISK_ENTRIES_ONLY(4); any other bit -> 87. CASE_SENSITIVE does not
    //   change matching on a case-insensitive directory (ex_case_sensitive_*),
    //   which is what every Vitreo directory is.
    if (info_level > 1 || search_op > 2 || (flags & ~0x7u) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(invalid_handle);
        return;
    }
    if (search_op == 2) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(invalid_handle);
        return;
    }

    if (!m_file_search_manager) {
        VITREO_TRACE("[k32ext] FindFirstFileExW: no FileSearchManager\n");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(invalid_handle);
        return;
    }

    auto path_res = m.read_wide_string(filename_ptr);
    if (path_res.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(invalid_handle);
        return;
    }
    const std::string& pattern = path_res.value();
    VITREO_TRACE("[k32ext] FindFirstFileExW: pattern=\"%s\"\n", pattern.c_str());

    FindData data{};
    u64 h = m_file_search_manager->find_first_file(pattern, data);
    if (h == 0) {
        VITREO_TRACE("[k32ext] FindFirstFileExW: no match -> INVALID_HANDLE_VALUE\n");
        m.set_return(invalid_handle);
        return;
    }

    write_find_data_w(m, data_ptr, data);

    VITREO_TRACE("[k32ext] FindFirstFileExW: handle=%llu first='%s' attrs=0x%x\n",
                static_cast<unsigned long long>(h), data.file_name.c_str(), data.attributes);
    m.set_return(h);
}

void Kernel32ExtManager::impl_FindFirstFileExA(Marshaler& m) {
    // FindFirstFileExW's contract (see impl_FindFirstFileExW) on a CP_ACP
    // pattern, filling WIN32_FIND_DATAA; INVALID_HANDLE_VALUE is pointer-wide.
    const u64 invalid = m.cpu_is_64bit() ? ~0ull : 0xFFFFFFFFull;
    const GuestAddr filename = m.arg_ptr(0);
    const u32 info_level = static_cast<u32>(m.arg(1));
    const GuestAddr data = m.arg_ptr(2);
    const u32 search_op = static_cast<u32>(m.arg(3));
    (void)m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    if (info_level > 1 || search_op > 2 || (flags & ~0x7u) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(invalid); return;
    }
    if (search_op == 2) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(invalid); return;
    }
    if (!m_file_search_manager) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(invalid); return;
    }
    auto path = m.read_ansi_string(filename);
    if (path.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(invalid); return;
    }
    FindData fd{};
    u64 h = m_file_search_manager->find_first_file(capsule::ansi_to_utf8(path.value()), fd);
    if (h == 0) { m.set_return(invalid); return; }
    write_find_data_a(m, data, fd);
    m.set_return(h);
}

} // namespace vitreo::winapi::kernel32
