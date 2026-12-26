// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_time.cpp
/// @brief GetFileTime, SetFileTime and CompareFileTime.
///
/// The FILETIME exports on a file handle (Kernel32ExtManager's GetFileTime,
/// FileOpsManager's SetFileTime) and the FILETIME ordering export.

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
#include "winapi/kernel32/filesystem/file_ops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// File Time
// =============================================================================

void Kernel32ExtManager::impl_CompareFileTime(Marshaler& m) {
    // LONG CompareFileTime(const FILETIME* lpFileTime1, const FILETIME* lpFileTime2)
    GuestAddr ft1 = m.arg_ptr(0);
    GuestAddr ft2 = m.arg_ptr(1);

    u64 time1 = 0;
    u64 time2 = 0;

    auto lo1 = m_memory.read_u32(ft1);
    auto hi1 = m_memory.read_u32(ft1 + 4);
    if (lo1.is_ok() && hi1.is_ok()) {
        time1 = (static_cast<u64>(hi1.value()) << 32) | lo1.value();
    }

    auto lo2 = m_memory.read_u32(ft2);
    auto hi2 = m_memory.read_u32(ft2 + 4);
    if (lo2.is_ok() && hi2.is_ok()) {
        time2 = (static_cast<u64>(hi2.value()) << 32) | lo2.value();
    }

    i32 result = 0;
    if (time1 < time2) result = -1;
    else if (time1 > time2) result = 1;

    m.set_return(static_cast<u64>(static_cast<u32>(result)));
}

void Kernel32ExtManager::impl_GetFileTime(Marshaler& m) {
    // BOOL GetFileTime(HANDLE hFile, LPFILETIME lpCreationTime,
    //                  LPFILETIME lpLastAccessTime, LPFILETIME lpLastWriteTime)
    //
    // Microsoft Learn: every non-NULL pointer receives that time as a FILETIME
    // (100 ns intervals since 1601-01-01 UTC). Reporting TRUE while storing
    // nothing leaves the caller's structures at whatever they held, which
    // callers read back as a zero FILETIME -- a value no real file has.
    // Converting that zero FILETIME fails the caller's rotation.
    const Handle h_file = static_cast<Handle>(m.arg(0));
    const GuestAddr creation_ptr = m.arg_ptr(1);
    const GuestAddr access_ptr = m.arg_ptr(2);
    const GuestAddr write_ptr = m.arg_ptr(3);

    capsule::FileHandle vfs_handle = capsule::INVALID_FILE_HANDLE;
    if (m_file_manager != nullptr) {
        vfs_handle = m_file_manager->vfs_handle_for(h_file);
    }
    if (vfs_handle == capsule::INVALID_FILE_HANDLE &&
        m_ntdll_ext_manager != nullptr) {
        if (auto nt_handle = m_ntdll_ext_manager->vfs_handle_for(h_file);
            nt_handle.has_value()) {
            vfs_handle = nt_handle.value();
        }
    }
    if (vfs_handle == capsule::INVALID_FILE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        VITREO_TRACE("[file] GetFileTime(0x%x) -> FALSE (unknown handle)\n",
                     h_file);
        m.set_return(0);
        return;
    }

    auto info_result = m_vfs.stat_handle(vfs_handle);
    if (info_result.is_err()) {
        set_last_error(vfs_error_to_win32(info_result.error()));
        VITREO_TRACE("[file] GetFileTime(0x%x) -> FALSE (%s)\n", h_file,
                     capsule::vfs_error_to_string(info_result.error()));
        m.set_return(0);
        return;
    }

    const capsule::FileInfo& info = info_result.value();
    const auto write_filetime = [&](GuestAddr address, u64 value) {
        if (address == 0) return;
        (void)m_memory.write_u32(address, static_cast<u32>(value));
        (void)m_memory.write_u32(address + 4, static_cast<u32>(value >> 32));
    };
    write_filetime(creation_ptr, info.creation_time);
    write_filetime(access_ptr, info.last_access_time);
    write_filetime(write_ptr, info.last_write_time);

    VITREO_TRACE("[file] GetFileTime(0x%x) write=%llu -> TRUE\n", h_file,
                 static_cast<unsigned long long>(info.last_write_time));
    m.set_return(1); // TRUE
}

void FileOpsManager::impl_SetFileTime(Marshaler& m) {
    // BOOL SetFileTime(HANDLE hFile, const FILETIME* lpCreationTime,
    //                  const FILETIME* lpLastAccessTime, const FILETIME* lpLastWriteTime)
    // Learn: needs FILE_WRITE_ATTRIBUTES; NULL or a zero FILETIME leaves a
    // time unchanged; 0xFFFFFFFF/0xFFFFFFFF stops I/O through this handle
    // from updating that time. Full 100 ns precision, pre-1970 included
    // (files_meta_probe "# times").
    const auto h = static_cast<Handle>(m.arg(0));
    const GuestAddr pointers[3] = {m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3)};
    u64 values[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        if (pointers[i] == 0) continue;
        auto lo = m_memory.read_u32(pointers[i]);
        auto hi = m_memory.read_u32(pointers[i] + 4);
        if (lo.is_err() || hi.is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
        values[i] = (static_cast<u64>(hi.value()) << 32) | lo.value();
    }
    const capsule::FileHandle vfs_h = m_file_manager != nullptr
        ? m_file_manager->vfs_handle_for(h) : capsule::INVALID_FILE_HANDLE;
    if (vfs_h == capsule::INVALID_FILE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    constexpr u32 FILE_WRITE_ATTRIBUTES = 0x0100;
    constexpr u32 GENERIC_WRITE_RIGHT = 0x40000000u;
    constexpr u32 GENERIC_ALL_RIGHT = 0x10000000u;
    constexpr u32 MAXIMUM_ALLOWED_RIGHT = 0x02000000u;
    const u32 access = m_file_manager->handle_table().get_access(h);
    if ((access & (FILE_WRITE_ATTRIBUTES | GENERIC_WRITE_RIGHT | GENERIC_ALL_RIGHT |
                   MAXIMUM_ALLOWED_RIGHT)) == 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);  // SetFileTime_read_only_handle
        m.set_return(0);
        return;
    }
    auto r = m_vfs.set_file_times_ft(vfs_h, pointers[0] ? &values[0] : nullptr,
                                     pointers[1] ? &values[1] : nullptr,
                                     pointers[2] ? &values[2] : nullptr);
    if (r.is_err()) {
        set_last_error(vfs_error_to_win32(r.error()));
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
