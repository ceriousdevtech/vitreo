// SPDX-License-Identifier: LGPL-2.1-only

/// @file volume_info.cpp
/// @brief Drive and volume queries and volume enumeration.
///
/// GetDriveTypeA, GetDiskFreeSpaceExA, GetVolumeInformationA,
/// GetLogicalDriveStringsA, GetVolumePathNameA/W,
/// GetVolumeNameForVolumeMountPointA/W, GetVolumePathNamesForVolumeNameA/W
/// and FindFirstVolumeA/W / FindNextVolumeA/W / FindVolumeClose.

#include "winapi/kernel32/filesystem/drive_type.hpp"
#include "winapi/kernel32/filesystem/volume_names.hpp"
#include <vitreo/case_fold.hpp>
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/sync/srw_word.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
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

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Drive and volume queries
// =============================================================================

void Kernel32ExtManager::impl_GetDriveTypeA(Marshaler& m) {
    m.set_return(query_drive_type(m, m_vfs, m_current_directory, false));
}

void Kernel32ExtManager::impl_GetDiskFreeSpaceExA(Marshaler& m) {
    get_disk_free_space_ex(m, false);
}

namespace {

constexpr u64 kInvalidHandle32 = 0xFFFFFFFFull;

/// Store @p s and its NUL as WCHARs or bytes. The names are ASCII.
bool put_name(Marshaler& m, GuestAddr buf, u32 cch, std::string_view s, bool wide) {
    if (buf == 0 || cch < s.size() + 1) return false;
    for (usize i = 0; i <= s.size(); ++i) {
        const u8 c = i < s.size() ? static_cast<u8>(s[i]) : 0;
        (void)(wide ? m.write_u16(buf + i * 2, c) : m.write_u8(buf + i, c));
    }
    return true;
}

std::optional<std::string> read_name(Marshaler& m, GuestAddr ptr, bool wide) {
    if (ptr == 0) return std::nullopt;
    auto value = wide ? m.read_wide_string(ptr) : m.read_ansi_string(ptr);
    if (value.is_err()) return std::nullopt;
    return wide ? value.value() : capsule::ansi_to_utf8(value.value());
}

/// An open FindFirstVolume search: the volume names when it began and the
/// next one to return. Learn (FindVolumeClose): the handle is closed only by
/// FindVolumeClose, so it lives here and not in the handle table.
struct VolumeSearch {
    std::vector<std::string> names;
    usize next = 0;
};

std::mutex g_volume_search_mutex;
std::unordered_map<u64, VolumeSearch> g_volume_searches;
u64 g_next_volume_search = 0x56010000u;

void find_first_volume(Marshaler& m, capsule::Vfs& vfs, bool wide) {
    // HANDLE FindFirstVolumeW(LPWSTR lpszVolumeName, DWORD cchBufferLength)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findfirstvolumew
    const GuestAddr buf = m.arg_ptr(0);
    const u32 cch = m.arg32(1);
    const u64 invalid = m.cpu_is_64bit() ? ~0ull : kInvalidHandle32;
    VolumeSearch search;
    for (char drive : volume_drives(vfs)) {
        if (auto name = volume_guid_path_for_drive(vfs, drive)) search.names.push_back(*name);
    }
    // No volume at all, and a buffer that cannot take the name, both fail
    // without a search handle. Needs oracle rows for both errors.
    if (search.names.empty()) {
        set_last_error(error_codes::ERROR_NO_MORE_FILES);
        m.set_return(invalid);
        return;
    }
    if (!put_name(m, buf, cch, search.names[0], wide)) {
        set_last_error(error_codes::ERROR_FILENAME_EXCED_RANGE);
        m.set_return(invalid);
        return;
    }
    search.next = 1;
    std::lock_guard lock(g_volume_search_mutex);
    const u64 handle = g_next_volume_search;
    g_next_volume_search += 8;
    g_volume_searches.emplace(handle, std::move(search));
    m.set_return(handle);
}

void find_next_volume(Marshaler& m, bool wide) {
    // BOOL FindNextVolumeW(HANDLE hFindVolume, LPWSTR lpszVolumeName,
    //                      DWORD cchBufferLength)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findnextvolumew
    const u64 handle = m.cpu_is_64bit() ? m.arg(0) : static_cast<u32>(m.arg(0));
    const GuestAddr buf = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    std::lock_guard lock(g_volume_search_mutex);
    const auto it = g_volume_searches.find(handle);
    if (it == g_volume_searches.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    VolumeSearch& search = it->second;
    if (search.next >= search.names.size()) {
        set_last_error(error_codes::ERROR_NO_MORE_FILES);  // Learn
        m.set_return(0u);
        return;
    }
    // A short buffer leaves the search where it was (volume_guid_probe).
    if (!put_name(m, buf, cch, search.names[search.next], wide)) {
        set_last_error(error_codes::ERROR_FILENAME_EXCED_RANGE);
        m.set_return(0u);
        return;
    }
    ++search.next;
    m.set_return(1u);
}

/// The volume GUID path of a mount point string, or the Win32 error. Learn
/// (GetVolumeNameForVolumeMountPoint): a drive letter "X:\", a volume GUID
/// path, or a mounted folder, always with the trailing backslash.
std::optional<std::string> volume_name_for_mount_point(capsule::Vfs& vfs,
                                                       std::string_view point,
                                                       u32& error) {
    if (point.empty() || point.back() != '\\') {
        error = error_codes::ERROR_INVALID_NAME;
        return std::nullopt;
    }
    std::string path(point);
    if (auto guid = split_volume_guid_path(point)) {
        const auto drive = drive_for_volume_guid(vfs, guid->guid);
        if (!drive) {
            error = error_codes::ERROR_PATH_NOT_FOUND;
            return std::nullopt;
        }
        if (guid->rest == "\\") return volume_guid_path_for_drive(vfs, *drive);
        path = std::string(1, *drive) + ":" + std::string(guid->rest);
    } else if (path.starts_with("\\\\?\\")) {
        path.erase(0, 4);  // Naming a Volume: "\\?\" is not part of the path
    }
    if (path.size() < 3 || path[1] != ':' || (path[2] != '\\' && path[2] != '/')) {
        error = error_codes::ERROR_INVALID_NAME;
        return std::nullopt;
    }
    const char letter = ascii_upper(path[0]);
    if (letter < 'A' || letter > 'Z' || !vfs.is_drive_mounted(letter)) {
        error = error_codes::ERROR_FILE_NOT_FOUND;
        return std::nullopt;
    }
    if (path.size() == 3) return volume_guid_path_for_drive(vfs, letter);
    // Vitreo has no mounted folders: a directory that exists is not a mount
    // point (files_ns_probe GetDriveTypeW_subdir leaves
    // ERROR_NOT_A_REPARSE_POINT from this query).
    if (auto st = vfs.stat(path); st.is_err()) {
        error = vfs_error_to_win32(st.error());
        return std::nullopt;
    }
    error = error_codes::ERROR_NOT_A_REPARSE_POINT;
    return std::nullopt;
}

void get_volume_name_for_volume_mount_point(Marshaler& m, capsule::Vfs& vfs, bool wide) {
    // BOOL GetVolumeNameForVolumeMountPointW(LPCWSTR lpszVolumeMountPoint,
    //                                        LPWSTR lpszVolumeName,
    //                                        DWORD cchBufferLength)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumenameforvolumemountpointw
    const auto point = read_name(m, m.arg_ptr(0), wide);
    const GuestAddr buf = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    if (cch == 0 || buf == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    if (wide) (void)m.write_u16(buf, 0);
    u32 error = error_codes::ERROR_INVALID_PARAMETER;
    const auto name = point ? volume_name_for_mount_point(vfs, *point, error) : std::nullopt;
    if (!name) {
        set_last_error(error);
        m.set_return(0u);
        return;
    }
    if (!put_name(m, buf, cch, *name, wide)) {
        set_last_error(error_codes::ERROR_FILENAME_EXCED_RANGE);
        m.set_return(0u);
        return;
    }
    // last_error_on_success_probe: GetVolumeNameForVolumeMountPointW ok
    // err=0xea (final_path_probe volume_guid too).
    set_last_error(error_codes::ERROR_MORE_DATA);
    m.set_return(1u);
}

void get_volume_path_names_for_volume_name(Marshaler& m, capsule::Vfs& vfs, bool wide) {
    // BOOL GetVolumePathNamesForVolumeNameW(LPCWSTR lpszVolumeName,
    //     LPWCH lpszVolumePathNames, DWORD cchBufferLength,
    //     PDWORD lpcchReturnLength)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumepathnamesforvolumenamew
    const auto name = read_name(m, m.arg_ptr(0), wide);
    const GuestAddr buf = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    const GuestAddr length_out = m.arg_ptr(3);
    // Naming a Volume: the input volume GUID path needs its trailing
    // backslash. Malformed names fail ERROR_INVALID_NAME, a well-formed name
    // of no volume ERROR_FILE_NOT_FOUND; both need oracle rows.
    const auto guid = name ? split_volume_guid_path(*name) : std::nullopt;
    if (!guid || guid->rest != "\\") {
        set_last_error(error_codes::ERROR_INVALID_NAME);
        m.set_return(0u);
        return;
    }
    const auto drive = drive_for_volume_guid(vfs, guid->guid);
    if (!drive) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0u);
        return;
    }
    // One entry per volume. The ANSI wrapper converts the partial wide result
    // with a terminating byte; on failure its reported length is still bytes
    // of the wide result (volume_guid_probe).
    const char entry[] = {*drive, ':', '\\', '\0', '\0'};
    constexpr u32 required = sizeof(entry);
    const bool enough = cch >= required;
    u32 length = required;
    if (!enough && cch == required - 2) ++length;
    if (!wide) {
        if (!enough) length *= sizeof(u16);
        else if (cch == required) --length;
    }
    if (length_out != 0) (void)m.write_u32(length_out, length);

    if (buf != 0) {
        const u32 count = std::min(cch, required);
        for (u32 i = 0; i < count; ++i) {
            if (wide) {
                (void)m.write_u16(buf + i * 2, static_cast<u8>(entry[i]));
            } else {
                const char c = !enough && i + 1 == count ? 0 : entry[i];
                (void)m.write_u8(buf + i, static_cast<u8>(c));
            }
        }
    }
    set_last_error(error_codes::ERROR_MORE_DATA);
    m.set_return(enough ? 1u : 0u);
}

/// GetVolumePathName's answer for @p path: the volume mount point, or
/// nullopt with @p error.
std::optional<std::string> volume_path_name(capsule::Vfs& vfs, std::string_view path, u32& error) {
    // Learn: a path without a valid volume qualifier names the boot volume.
    const std::string boot = "C:\\";
    if (auto guid = split_volume_guid_path(path)) {
        if (drive_for_volume_guid(vfs, guid->guid) && (guid->rest.empty() || guid->rest[0] == '\\')) {
            return std::string(path.substr(0, path.size() - guid->rest.size())) + "\\";
        }
        return boot;
    }
    std::string_view prefix;
    std::string_view rest = path;
    if (path.starts_with("\\\\?\\") || path.starts_with("\\\\.\\")) {
        prefix = path.substr(0, 4);
        rest = path.substr(4);
        if (rest.size() < 2 || rest[1] != ':') {
            // "\\?\UNC\...", devices: Vitreo has no remote shares or
            // device volumes (Learn: an invalid remote path is error 123).
            error = error_codes::ERROR_INVALID_NAME;
            return std::nullopt;
        }
    } else if (path.starts_with("\\\\") || path.starts_with("//")) {
        error = error_codes::ERROR_INVALID_NAME;
        return std::nullopt;
    }
    if (rest.size() >= 2 && rest[1] == ':') {
        const char letter = ascii_upper(rest[0]);
        if (letter >= 'A' && letter <= 'Z' && vfs.is_drive_mounted(letter)) {
            return std::string(prefix) + std::string(rest.substr(0, 2)) + "\\";
        }
    }
    return boot;
}

void get_volume_path_name(Marshaler& m, capsule::Vfs& vfs, bool wide) {
    // BOOL GetVolumePathNameW(LPCWSTR lpszFileName, LPWSTR lpszVolumePathName,
    //                         DWORD cchBufferLength)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumepathnamew
    const auto path = read_name(m, m.arg_ptr(0), wide);
    const GuestAddr buf = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    if (!path) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);  // needs an oracle row
        m.set_return(0u);
        return;
    }
    if (path->empty()) {
        set_last_error(error_codes::ERROR_SUCCESS);  // Learn: fails, last error 0
        m.set_return(0u);
        return;
    }
    u32 error = 0;
    auto root = volume_path_name(vfs, *path, error);
    if (!root) {
        set_last_error(error);
        m.set_return(0u);
        return;
    }
    // Learn: a buffer one character short receives the root without its
    // trailing backslash; shorter fails (the error needs an oracle row).
    if (cch == root->size()) root->pop_back();
    if (!put_name(m, buf, cch, *root, wide)) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0u);
        return;
    }
    // last_error_on_success_probe GetVolumePathNameW ok err=0xea; the ANSI
    // entry is assumed to match.
    set_last_error(error_codes::ERROR_MORE_DATA);
    m.set_return(1u);
}

}  // namespace

void Kernel32ExtManager::impl_GetVolumeInformationA(Marshaler& m) {
    // BOOL GetVolumeInformationA(LPCSTR lpRootPathName, LPSTR lpVolumeNameBuffer,
    //     DWORD nVolumeNameSize, LPDWORD lpVolumeSerialNumber,
    //     LPDWORD lpMaximumComponentLength, LPDWORD lpFileSystemFlags,
    //     LPSTR lpFileSystemNameBuffer, DWORD nFileSystemNameSize)
    // The W rules (files_ns_probe) with byte-sized CP_ACP buffers.
    const GuestAddr root_ptr = m.arg_ptr(0);
    const GuestAddr vol_buf = m.arg_ptr(1);
    const u32 vol_buf_size = m.arg32(2);
    const GuestAddr serial_ptr = m.arg_ptr(3);
    const GuestAddr max_comp_ptr = m.arg_ptr(4);
    const GuestAddr fs_flags_ptr = m.arg_ptr(5);
    const GuestAddr fs_buf = m.arg_ptr(6);
    const u32 fs_buf_size = m.arg32(7);
    std::string root = "C:\\";
    if (root_ptr != 0) {
        auto value = read_name(m, root_ptr, /*wide=*/false);
        if (!value) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0u);
            return;
        }
        root = *value;
    }
    u32 error = 0;
    const auto volume = query_volume_information(m_vfs, root, error);
    if (!volume) {
        set_last_error(error);
        m.set_return(0u);
        return;
    }
    const auto fits = [](GuestAddr buf, u32 size, const std::string& s) {
        return buf == 0 || s.size() + 1 <= size;
    };
    const std::string label = utf8_to_acp(volume->label);
    const std::string filesystem = utf8_to_acp(volume->filesystem);
    if (!fits(vol_buf, vol_buf_size, label) || !fits(fs_buf, fs_buf_size, filesystem)) {
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0u);
        return;
    }
    if (vol_buf != 0) (void)m_memory.write_bytes(vol_buf, reinterpret_cast<const Byte*>(label.c_str()), label.size() + 1);
    if (fs_buf != 0) (void)m_memory.write_bytes(fs_buf, reinterpret_cast<const Byte*>(filesystem.c_str()), filesystem.size() + 1);
    if (serial_ptr != 0) (void)m_memory.write_u32(serial_ptr, volume->serial);
    if (max_comp_ptr != 0) (void)m_memory.write_u32(max_comp_ptr, volume->max_component_length);
    if (fs_flags_ptr != 0) (void)m_memory.write_u32(fs_flags_ptr, volume->filesystem_flags);
    m.set_return(1u);
}

void Kernel32ExtManager::impl_GetLogicalDriveStringsA(Marshaler& m) {
    u32 buf_size  = static_cast<u32>(m.arg(0));
    GuestAddr buf = m.arg_ptr(1);

    const auto drives = m_vfs.mounted_drives();
    const u32 required = static_cast<u32>(drives.size() * 4 + 1);
    if (buf == 0 || buf_size < required) {
        m.set_return(required);
        return;
    }
    GuestAddr cursor = buf;
    for (char drive : drives) {
        (void)m_memory.write_u8(cursor++, static_cast<u8>(drive));
        (void)m_memory.write_u8(cursor++, ':');
        (void)m_memory.write_u8(cursor++, '\\');
        (void)m_memory.write_u8(cursor++, 0);
    }
    (void)m_memory.write_u8(cursor, 0);
    m.set_return(required - 1);
}

void Kernel32ExtManager::impl_GetVolumePathNameA(Marshaler& m) {
    get_volume_path_name(m, m_vfs, /*wide=*/false);
}

void Kernel32ExtManager::impl_GetVolumePathNameW(Marshaler& m) {
    get_volume_path_name(m, m_vfs, /*wide=*/true);
}

void Kernel32ExtManager::impl_GetVolumeNameForVolumeMountPointW(Marshaler& m) {
    get_volume_name_for_volume_mount_point(m, m_vfs, /*wide=*/true);
}

void Kernel32ExtManager::impl_GetVolumeNameForVolumeMountPointA(Marshaler& m) {
    get_volume_name_for_volume_mount_point(m, m_vfs, /*wide=*/false);
}

void Kernel32ExtManager::impl_GetVolumePathNamesForVolumeNameW(Marshaler& m) {
    get_volume_path_names_for_volume_name(m, m_vfs, /*wide=*/true);
}

void Kernel32ExtManager::impl_GetVolumePathNamesForVolumeNameA(Marshaler& m) {
    get_volume_path_names_for_volume_name(m, m_vfs, /*wide=*/false);
}

void Kernel32ExtManager::impl_FindFirstVolumeW(Marshaler& m) {
    find_first_volume(m, m_vfs, /*wide=*/true);
}

void Kernel32ExtManager::impl_FindFirstVolumeA(Marshaler& m) {
    find_first_volume(m, m_vfs, /*wide=*/false);
}

void Kernel32ExtManager::impl_FindNextVolumeW(Marshaler& m) {
    find_next_volume(m, /*wide=*/true);
}

void Kernel32ExtManager::impl_FindNextVolumeA(Marshaler& m) {
    find_next_volume(m, /*wide=*/false);
}

void Kernel32ExtManager::impl_FindVolumeClose(Marshaler& m) {
    // BOOL FindVolumeClose(HANDLE hFindVolume)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-findvolumeclose
    const u64 handle = m.cpu_is_64bit() ? m.arg(0) : static_cast<u32>(m.arg(0));
    std::lock_guard lock(g_volume_search_mutex);
    if (g_volume_searches.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0u);
        return;
    }
    m.set_return(1u);
}

} // namespace vitreo::winapi::kernel32
