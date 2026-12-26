// SPDX-License-Identifier: LGPL-2.1-only

/// @file volume_names.cpp
/// @brief Volume GUID paths of the guest drives (see volume_names.hpp).

#include "winapi/kernel32/filesystem/volume_names.hpp"
#include <vitreo/case_fold.hpp>
#include "winapi/system/ntdll/error/error.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"

#include <algorithm>

namespace vitreo::winapi::inline kernel32 {



std::vector<char> volume_drives(capsule::Vfs& vfs) {
    std::vector<char> drives = vfs.mounted_drives();
    std::sort(drives.begin(), drives.end());
    return drives;
}

std::optional<std::string> volume_guid_path_for_drive(capsule::Vfs& vfs, char letter) {
    return vfs.volume_guid_path(letter);
}

std::optional<VolumeGuidPrefix> split_volume_guid_path(std::string_view path) {
    const auto volume = capsule::split_volume_guid_path(path);
    if (!volume) return std::nullopt;
    return VolumeGuidPrefix{std::string(volume->guid), volume->rest};
}

std::optional<char> drive_for_volume_guid(capsule::Vfs& vfs, std::string_view guid) {
    return vfs.volume_guid_drive(guid);
}

std::optional<std::string> device_path_for_volume_guid(
    capsule::Vfs& vfs, std::string_view path, u32& error) {
    const auto guid = split_volume_guid_path(path);
    if (!guid || !guid->rest.empty()) return std::nullopt;
    const auto drive = drive_for_volume_guid(vfs, guid->guid);
    if (!drive) {
        error = error_codes::ERROR_FILE_NOT_FOUND;
        return std::string();
    }
    return std::string("\\\\.\\") + *drive + ":";
}

std::optional<VolumeInformation> query_volume_information(capsule::Vfs& vfs,
                                                          std::string_view root,
                                                          u32& error) {
    constexpr u32 kCaseSensitiveSearch = 0x1;
    constexpr u32 kCasePreservedNames = 0x2;
    constexpr u32 kUnicodeOnDisk = 0x4;
    constexpr u32 kPersistentAcls = 0x8;

    char letter = 0;
    if (auto guid = split_volume_guid_path(root)) {
        // Learn (Naming a Volume): functions taking a volume GUID path need
        // the trailing backslash; the root is that path and nothing longer.
        if (guid->rest.empty()) {
            error = error_codes::ERROR_INVALID_NAME;
            return std::nullopt;
        }
        if (guid->rest != "\\") {
            error = error_codes::ERROR_DIR_NOT_ROOT;
            return std::nullopt;
        }
        const auto drive = drive_for_volume_guid(vfs, guid->guid);
        if (!drive) {
            error = error_codes::ERROR_PATH_NOT_FOUND;
            return std::nullopt;
        }
        letter = *drive;
    } else {
        const bool slash = !root.empty() && (root.back() == '\\' || root.back() == '/');
        if (!slash) {
            error = error_codes::ERROR_INVALID_NAME;
            return std::nullopt;
        }
        if (!(root.size() == 3 && root[1] == ':')) {
            error = error_codes::ERROR_DIR_NOT_ROOT;
            return std::nullopt;
        }
        letter = ascii_upper(root[0]);
        if (letter < 'A' || letter > 'Z' || !vfs.is_drive_mounted(letter)) {
            error = error_codes::ERROR_PATH_NOT_FOUND;
            return std::nullopt;
        }
    }

    const std::string root_path = std::string(1, letter) + ":\\";
    capsule::VolumeInfo volume{};
    auto resolved = vfs.resolve_components(root_path);
    const bool has_volume = resolved.is_ok() && resolved.value().first->volume_info(volume);
    VolumeInformation info;
    info.drive = letter;
    info.label = has_volume ? volume.label : std::string{};
    info.filesystem = has_volume ? volume.filesystem_name : std::string{"NTFS"};
    info.max_component_length = has_volume ? volume.max_component_length : 255u;
    info.filesystem_flags = has_volume
        ? volume.filesystem_flags
        : (kCaseSensitiveSearch | kCasePreservedNames | kUnicodeOnDisk | kPersistentAcls);
    // Serial matches BY_HANDLE_FILE_INFORMATION.dwVolumeSerialNumber (host
    // st_dev truncated) for a file on the same volume (files_ns_probe).
    info.serial = 0x12345678u;
    if (auto st = vfs.stat(root_path); st.is_ok()) {
        info.serial = static_cast<u32>(st.value().volume_id);
    }
    return info;
}

} // namespace vitreo::winapi::kernel32
