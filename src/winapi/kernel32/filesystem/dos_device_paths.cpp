// SPDX-License-Identifier: LGPL-2.1-only

/// @file dos_device_paths.cpp
/// @brief QueryDosDeviceA/W and GetFinalPathNameByHandleA/W.
///
/// The MS-DOS device namespace: the drive-to-NT-device mapping
/// (nt_device_for_drive, win32_to_nt_device_path) and the two export families
/// that report it.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/filesystem/volume_names.hpp"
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

namespace vitreo::winapi::inline kernel32 {

namespace {

bool drive_is_optical(capsule::Vfs& vfs, char letter) {
    auto resolved = vfs.resolve_components(std::string(1, letter) + ":\\");
    return resolved.is_ok() && resolved.value().first->is_optical();
}

}  // namespace

/// The NT device an MS-DOS drive name links to, or nullopt for a letter
/// with no drive. On Windows (query_dos_device_probe) C: is
/// \Device\HarddiskVolume3 and the CD-ROM drives are \Device\CdRom0 and
/// \Device\CdRom1 in letter order; Vitreo lays its drives out the same
/// way: C: is HarddiskVolume3, the other fixed drives follow it in letter
/// order, and optical drives are CdRom0, CdRom1, ... in letter order.
std::optional<std::string> nt_device_for_drive(capsule::Vfs& vfs, char letter) {
    letter = static_cast<char>(std::toupper(static_cast<unsigned char>(letter)));
    if (letter < 'A' || letter > 'Z' || !vfs.is_drive_mounted(letter)) {
        return std::nullopt;
    }
    std::vector<char> drives = vfs.mounted_drives();
    std::sort(drives.begin(), drives.end());
    const bool optical = drive_is_optical(vfs, letter);
    if (!optical && letter == 'C') return std::string("\\Device\\HarddiskVolume3");
    u32 before = 0;
    for (char drive : drives) {
        if (drive >= letter) break;
        if (drive_is_optical(vfs, drive) == optical && (optical || drive != 'C')) {
            ++before;
        }
    }
    return optical ? "\\Device\\CdRom" + std::to_string(before)
                   : "\\Device\\HarddiskVolume" + std::to_string(4 + before);
}

std::optional<std::string> win32_to_nt_device_path(capsule::Vfs& vfs,
                                                   std::string_view path) {
    if (path.size() < 2 || path[1] != ':') return std::nullopt;
    auto device = nt_device_for_drive(vfs, path[0]);
    if (!device) return std::nullopt;
    std::string out = *device;
    for (char c : path.substr(2)) out.push_back(c == '/' ? '\\' : c);
    return out;
}

namespace {

/// QueryDosDevice's answer: the characters it stores (each target string
/// and the list's final terminator) or the Win32 error.
struct DosDeviceAnswer {
    std::string chars;
    u32 error = 0;
};

/// @p name nullopt is the NULL lpDeviceName: every MS-DOS device name.
/// Vitreo's are its drive letters and NUL (Windows lists more). Every rule
/// is query_dos_device_probe.expected (x86 == x64).
DosDeviceAnswer query_dos_device(capsule::Vfs& vfs,
                                 const std::optional<std::string>& name) {
    std::vector<char> drives = vfs.mounted_drives();
    std::sort(drives.begin(), drives.end());
    const auto target_of = [&](std::string_view device) -> std::optional<std::string> {
        std::string upper(device);
        for (char& c : upper) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (upper == "NUL") return std::string("\\Device\\Null");
        if (upper.size() == 2 && upper[1] == ':') {
            return nt_device_for_drive(vfs, upper[0]);
        }
        // "Volume{GUID}" links to the volume's device too (Learn, Displaying
        // Volume Paths, queries it for each FindNextVolumeW name).
        if (auto guid = split_volume_guid_path("\\\\?\\" + std::string(device));
            guid && guid->rest.empty()) {
            if (auto drive = drive_for_volume_guid(vfs, guid->guid)) {
                return nt_device_for_drive(vfs, *drive);
            }
        }
        return std::nullopt;
    };
    DosDeviceAnswer answer;
    if (!name.has_value()) {
        for (char drive : drives) {
            answer.chars += std::string(1, drive) + ":";
            answer.chars.push_back('\0');
        }
        for (char drive : drives) {
            if (auto guid = volume_guid_path_for_drive(vfs, drive)) {
                answer.chars += guid->substr(4, guid->size() - 5);
                answer.chars.push_back('\0');
            }
        }
        answer.chars += "NUL";
        answer.chars.push_back('\0');
        answer.chars.push_back('\0');
        return answer;
    }
    // The name is looked up in the object directory: an empty name, or a
    // path beneath a device's link, is ERROR_INVALID_HANDLE ("empty",
    // "C:\\", "NUL\\"); beneath a name that is not there it is
    // ERROR_PATH_NOT_FOUND ("unmapped Q:\\"); a missing name is
    // ERROR_FILE_NOT_FOUND ("C", "unmapped Q:").
    if (name->empty()) {
        answer.error = error_codes::ERROR_INVALID_HANDLE;
        return answer;
    }
    const usize separator = name->find('\\');
    if (separator != std::string::npos) {
        answer.error = target_of(std::string_view(*name).substr(0, separator))
                           ? error_codes::ERROR_INVALID_HANDLE
                           : error_codes::ERROR_PATH_NOT_FOUND;
        return answer;
    }
    const auto target = target_of(*name);
    if (!target.has_value()) {
        answer.error = error_codes::ERROR_FILE_NOT_FOUND;
        return answer;
    }
    answer.chars = *target;
    answer.chars.push_back('\0');
    answer.chars.push_back('\0');
    return answer;
}

// GetFinalPathNameByHandle dwFlags (Learn). FILE_NAME_OPENED (0x8) and every
// bit above the volume field are accepted and change nothing: on NTFS both
// name forms report the stored spelling (final_path_probe file_lc, badflags
// 0x10/0x100/0x80000000).
constexpr u32 kVolumeNameDos = 0x0;
constexpr u32 kVolumeNameGuid = 0x1;
constexpr u32 kVolumeNameNt = 0x2;
constexpr u32 kVolumeNameNone = 0x4;
constexpr u32 kVolumeNameMask = 0x7;

/// The final path of `handle` in the form `flags` selects, as UTF-8, or
/// nullopt with the last error set. Shared by the W and A exports; every rule
/// is from tools/oracle_probe/final_path_probe.expected (x86 == x64).
std::optional<std::string> final_path_by_handle(FileManager* files, capsule::Vfs& vfs,
                                                Handle handle, u32 flags) {
    // The volume field is validated before the handle is looked at
    // (bogus_badflags / event_badflags / nul_badflags all give 87).
    const u32 volume = flags & kVolumeNameMask;
    if (volume != kVolumeNameDos && volume != kVolumeNameGuid &&
        volume != kVolumeNameNt && volume != kVolumeNameNone) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return std::nullopt;
    }
    if (files == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    switch (files->handle_table().get_type(handle)) {
        case HandleType::File:
            break;
        case HandleType::Pipe:
            // NPFS objects cannot be named this way: a named pipe (either end)
            // fails ERROR_INVALID_FUNCTION, an anonymous one
            // ERROR_BAD_PATHNAME (named_pipe_server / _client, anon_pipe).
            set_last_error(files->named_pipe_file_name(handle).has_value()
                               ? error_codes::ERROR_INVALID_FUNCTION
                               : error_codes::ERROR_BAD_PATHNAME);
            return std::nullopt;
        case HandleType::Mailslot:
        case HandleType::ConsoleInput:
        case HandleType::ConsoleOutput:
        case HandleType::Device:
            // mailslot, conout, volume (\\.\C:).
            set_last_error(error_codes::ERROR_INVALID_FUNCTION);
            return std::nullopt;
        default:
            // NULL, INVALID_HANDLE_VALUE, closed, and non-file objects.
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            return std::nullopt;
    }
    const capsule::FileHandle vfs_handle = files->vfs_handle_for(handle);
    if (vfs_handle == capsule::INVALID_FILE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        return std::nullopt;
    }
    if (files->is_character_file(handle)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);  // nul_device
        return std::nullopt;
    }
    auto guest = vfs.final_path_for_handle(vfs_handle);
    if (guest.is_err()) {
        // PathNotFound: the object resolved outside every drive's root, the
        // documented "no drive letter" failure.
        set_last_error(vfs_error_to_win32(guest.error()));
        return std::nullopt;
    }
    const std::string& path = guest.value();  // "C:\\dir\\name", root "C:\\"
    if (volume == kVolumeNameNt) {
        // The drive's NT device, the one QueryDosDevice reports, then the
        // path; the last error is left alone (file / dir / root flags=2).
        const auto device = nt_device_for_drive(vfs, path[0]);
        if (!device.has_value()) {
            set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
            return std::nullopt;
        }
        return *device + path.substr(2);
    }
    if (volume == kVolumeNameDos) {
        // The DOS form clears the last error on its way to an answer, even
        // when the buffer then proves too small (file / sizes_dos rows);
        // VOLUME_NAME_NONE leaves it alone.
        set_last_error(0);
        return "\\\\?\\" + path;
    }
    if (volume == kVolumeNameGuid) {
        // The drive's volume GUID path, the one
        // GetVolumeNameForVolumeMountPointW reports, without its backslash,
        // then the path; the last error is cleared (file / file_lc flags=1,9).
        auto guid = volume_guid_path_for_drive(vfs, path[0]);
        if (!guid.has_value()) {
            set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
            return std::nullopt;
        }
        guid->pop_back();
        set_last_error(0);
        return *guid + path.substr(2);
    }
    return path.substr(2);  // VOLUME_NAME_NONE: "\\dir\\name", root "\\"
}

}  // namespace

void Kernel32ExtManager::impl_GetFinalPathNameByHandleW(Marshaler& m) {
    // DWORD GetFinalPathNameByHandleW(HANDLE hFile, LPWSTR lpszFilePath,
    //                                 DWORD cchFilePath, DWORD dwFlags)
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    const u32 flags = m.arg32(3);
    auto path = final_path_by_handle(m_file_manager, m_vfs, handle, flags);
    if (!path.has_value()) {
        m.set_return(0u);
        return;
    }
    std::vector<u16> wide = utf8_to_utf16(*path);
    const u32 length = static_cast<u32>(wide.size());
    // Learn: success returns the length without the NUL; a buffer that cannot
    // hold the string plus its NUL returns the size that can, and is left
    // untouched (sizes_dos cch 0..len, null_buf_cch0: ERROR_NOT_ENOUGH_MEMORY).
    if (cch <= length) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(length + 1);
        return;
    }
    wide.push_back(0);
    if (m_memory.write_bytes(buffer, reinterpret_cast<const Byte*>(wide.data()),
                             wide.size() * sizeof(u16)).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    VITREO_TRACE("[file] GetFinalPathNameByHandleW(0x%x, flags=0x%x) -> \"%s\"\n",
                 static_cast<unsigned>(handle), flags, path->c_str());
    m.set_return(length);
}

void Kernel32ExtManager::impl_GetFinalPathNameByHandleA(Marshaler& m) {
    // DWORD GetFinalPathNameByHandleA(HANDLE hFile, LPSTR lpszFilePath,
    //                                 DWORD cchFilePath, DWORD dwFlags)
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 cch = m.arg32(2);
    const u32 flags = m.arg32(3);
    auto path = final_path_by_handle(m_file_manager, m_vfs, handle, flags);
    if (!path.has_value()) {
        m.set_return(0u);
        return;
    }
    // CP_ACP, unmappable characters as '?' (A_cjk).
    std::string ansi = utf8_to_acp(*path);
    const u32 length = static_cast<u32>(ansi.size());
    // The ANSI export differs from the W one when the buffer is short: it
    // returns the length WITHOUT the NUL, writes nothing and sets no error of
    // its own (A_file_null_cch0 / A_file_exact / A_file_short). Callers that
    // test `ret < cch` for success still see a failure.
    if (cch <= length) {
        m.set_return(length);
        return;
    }
    ansi.push_back('\0');
    if (m_memory.write_bytes(buffer, reinterpret_cast<const Byte*>(ansi.data()),
                             ansi.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0u);
        return;
    }
    m.set_return(length);
}
void Kernel32ExtManager::impl_QueryDosDeviceW(Marshaler& m) {
    // DWORD QueryDosDeviceW(LPCWSTR lpDeviceName, LPWSTR lpTargetPath,
    //                       DWORD ucchMax)
    query_dos_device_export(m, /*wide=*/true);
}

void Kernel32ExtManager::impl_QueryDosDeviceA(Marshaler& m) {
    // DWORD QueryDosDeviceA(LPCSTR, LPSTR, DWORD): the same answer in bytes.
    query_dos_device_export(m, /*wide=*/false);
}

void Kernel32ExtManager::query_dos_device_export(Marshaler& m, bool wide) {
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr target = m.arg_ptr(1);
    const u32 max = m.arg32(2);
    std::optional<std::string> name;
    if (name_ptr != 0) {
        auto read = wide ? m.read_wide_string(name_ptr)
                         : m.read_ansi_string(name_ptr);
        name = read.is_ok() ? read.value() : std::string();
    }
    const DosDeviceAnswer answer = query_dos_device(m_vfs, name);
    if (answer.error != 0) {
        set_last_error(answer.error);
        m.set_return(0u);
        return;
    }
    // The names are ASCII. Success returns the characters stored and leaves
    // the last error alone; a buffer one character short still receives the
    // string before the call fails ("C: one short"), a shorter one nothing.
    const u32 count = static_cast<u32>(answer.chars.size());
    const u32 stored = max >= count ? count : (max + 1 == count ? max : 0);
    for (u32 i = 0; i < stored; ++i) {
        const u8 c = static_cast<u8>(answer.chars[i]);
        (void)(wide ? m.write_u16(target + i * 2, c) : m.write_u8(target + i, c));
    }
    if (stored < count) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0u);
        return;
    }
    m.set_return(count);
}
} // namespace vitreo::winapi::kernel32
