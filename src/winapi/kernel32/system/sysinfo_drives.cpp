// SPDX-License-Identifier: LGPL-2.1-only

/// @file sysinfo_drives.cpp
/// @brief SysInfoManager drive and volume queries.
///
/// get_disk_free_space_ex_w, get_volume_information_w, get_drive_type_w,
/// get_logical_drives and get_logical_drive_strings_w.

#include "sysinfo.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/filesystem/volume_names.hpp"
#include "winapi/kernel32/filesystem/drive_type.hpp"
#include "virtual_firmware.hpp"
#include "graphics/common/perf_diag.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <array>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <mach/mach_time.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/statvfs.h>
#endif

namespace vitreo::winapi::inline kernel32 {

bool SysInfoManager::get_disk_free_space_ex_w(const std::string& dir,
                                               GuestAddr free_caller,
                                               GuestAddr total_bytes,
                                               GuestAddr total_free,
                                               Marshaler& m) const {
#ifdef __APPLE__
    struct statvfs st{};
    if (statvfs("/", &st) != 0) {
        VITREO_TRACE("[sysinfo] GetDiskFreeSpaceExW: statvfs failed\n");
        return false;
    }

    u64 free_bytes  = static_cast<u64>(st.f_bavail) * static_cast<u64>(st.f_frsize);
    u64 total       = static_cast<u64>(st.f_blocks) * static_cast<u64>(st.f_frsize);
    u64 total_avail = static_cast<u64>(st.f_bfree)  * static_cast<u64>(st.f_frsize);

    if (free_caller) (void)m.write_u64(free_caller, free_bytes);
    if (total_bytes) (void)m.write_u64(total_bytes, total);
    if (total_free)  (void)m.write_u64(total_free,  total_avail);

    VITREO_TRACE("[sysinfo] GetDiskFreeSpaceExW(%s): free=%llu total=%llu\n",
                 dir.c_str(), free_bytes, total);
    return true;
#else
    (void)dir; (void)free_caller; (void)total_bytes; (void)total_free; (void)m;
    return false;
#endif
}

bool SysInfoManager::get_volume_information_w(GuestAddr root, GuestAddr vol_name_buf,
                                               u32 vol_name_size, GuestAddr serial,
                                               GuestAddr max_comp_len, GuestAddr flags,
                                               GuestAddr fs_name_buf, u32 fs_name_size,
                                               Marshaler& m) const {
    // Learn + files_ns_probe: trailing backslash required on a volume root
    // ("X:\" or "\\?\Volume{GUID}\"); query_volume_information has the
    // root errors; too-small name buffers are ERROR_BAD_LENGTH.
    std::string path;
    if (root == 0) {
        path = "C:\\";
    } else {
        auto path_res = m.read_wide_string(root);
        if (path_res.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return false;
        }
        path = path_res.value();
    }

    if (!m_vfs) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        return false;
    }
    u32 error = 0;
    const auto volume = query_volume_information(*m_vfs, path, error);
    if (!volume) {
        set_last_error(error);
        return false;
    }
    const std::string& label = volume->label;
    const std::string& filesystem = volume->filesystem;

    // Name buffers: when a non-zero size is requested the buffer must fit
    // the string plus the terminating NUL (files_ns_probe *_fs_exact /
    // *_label_zero). Size 0 with a non-null buffer is ERROR_BAD_LENGTH.
    auto write_name = [&](GuestAddr buf, u32 buf_chars,
                          const std::string& utf8) -> bool {
        if (buf == 0) return true;
        if (buf_chars == 0) return false;
        // Count UTF-16 units via write_wide_string's contract: ASCII labels
        // and "NTFS"/"CDFS" are BMP-only so char count == byte count.
        const u32 needed = static_cast<u32>(utf8.size()) + 1u;
        if (needed > buf_chars) return false;
        (void)m.write_wide_string(buf, utf8);
        return true;
    };

    if (!write_name(vol_name_buf, vol_name_size, label) ||
        !write_name(fs_name_buf, fs_name_size, filesystem)) {
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        return false;
    }

    if (serial) (void)m.write_u32(serial, volume->serial);
    if (max_comp_len) (void)m.write_u32(max_comp_len, volume->max_component_length);
    if (flags) (void)m.write_u32(flags, volume->filesystem_flags);

    VITREO_TRACE("[sysinfo] GetVolumeInformationW(%s) -> label='%s' fs='%s' "
                 "serial=0x%x flags=0x%x\n",
                 path.c_str(), label.c_str(), filesystem.c_str(),
                 volume->serial, volume->filesystem_flags);
    return true;
}

u32 SysInfoManager::get_drive_type_w(const std::string& path) const {
    constexpr u32 DRIVE_NO_ROOT_DIR = 1;
    constexpr u32 DRIVE_FIXED = 3;
    constexpr u32 DRIVE_CDROM = 5;

    if (m_vfs != nullptr) {
        if (const auto type = query_guid_drive_type(*m_vfs, path)) return *type;
    }

    std::string p = path;
    if (p.empty()) {
        // NULL root is handled by the thunk (current drive); empty string
        // from the guest is DRIVE_NO_ROOT_DIR (files_ns_probe).
        return DRIVE_NO_ROOT_DIR;
    }

    const bool drive_only = p.size() == 2 && p[1] == ':';
    const bool has_trailing =
        !p.empty() && (p.back() == '\\' || p.back() == '/');
    if (!drive_only && !has_trailing) {
        return DRIVE_NO_ROOT_DIR;
    }
    if (p.size() < 2 || p[1] != ':') {
        return DRIVE_NO_ROOT_DIR;
    }
    const char letter =
        static_cast<char>(std::toupper(static_cast<unsigned char>(p[0])));
    if (letter < 'A' || letter > 'Z' || !m_vfs) {
        return DRIVE_NO_ROOT_DIR;
    }
    const auto drives = m_vfs->mounted_drives();
    if (std::find(drives.begin(), drives.end(), letter) == drives.end()) {
        return DRIVE_NO_ROOT_DIR;
    }
    const std::string root = std::string(1, letter) + ":\\";
    auto resolved = m_vfs->resolve_components(root);
    if (resolved.is_ok() && resolved.value().first->is_optical()) {
        VITREO_TRACE("[sysinfo] GetDriveTypeW(%s) -> CDROM\n", path.c_str());
        return DRIVE_CDROM;
    }
    VITREO_TRACE("[sysinfo] GetDriveTypeW(%s) -> FIXED\n", path.c_str());
    return DRIVE_FIXED;
}

u32 SysInfoManager::get_logical_drives() const {
    u32 mask = 0;
    const std::vector<char> drives = m_vfs ? m_vfs->mounted_drives()
                                           : std::vector<char>{'C', 'D'};
    for (char drive : drives) {
        mask |= 1u << static_cast<u32>(drive - 'A');
    }
    VITREO_TRACE("[sysinfo] GetLogicalDrives -> 0x%x\n", mask);
    return mask;
}

u32 SysInfoManager::get_logical_drive_strings_w(u32 buf_len, GuestAddr buffer, Marshaler& m) const {
    const std::vector<char> drives = m_vfs ? m_vfs->mounted_drives()
                                           : std::vector<char>{'C'};
    const u32 required = static_cast<u32>(drives.size() * 4 + 1);
    if (buffer == 0 || buf_len < required) {
        return required;
    }
    GuestAddr cursor = buffer;
    for (char drive : drives) {
        const char16_t data[] = { static_cast<char16_t>(drive), u':', u'\\', u'\0' };
        (void)m.memory().write_bytes(cursor, reinterpret_cast<const Byte*>(data), sizeof(data));
        cursor += sizeof(data);
    }
    (void)m.memory().write_u16(cursor, 0);
    return required - 1;
}

} // namespace vitreo::winapi::kernel32
