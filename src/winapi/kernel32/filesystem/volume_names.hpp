// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file volume_names.hpp
/// @brief Volume GUID paths of the guest drives, and the volume-root
///        resolution every volume API shares.
///
/// Learn (Naming a Volume): a volume is named "\\?\Volume{GUID}\"; the
/// functions that take one require the trailing backslash and the ones that
/// return one supply it. Each mounted drive letter is one volume (as each is
/// one \Device\HarddiskVolumeN / \Device\CdRomN in QueryDosDevice), so the
/// mapping is one-to-one.

#include <vitreo/common.hpp>
#include "capsule/vfs/win32_namespace_path.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::capsule {
class Vfs;
}

namespace vitreo::winapi::inline kernel32 {

/// Characters in "\\?\Volume{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}\",
/// without the NUL.
inline constexpr usize kVolumeGuidPathChars = 49;

/// The volume GUID path of drive @p letter with its trailing backslash and
/// lower-case hex, or nullopt for a letter with no drive. The GUID is an
/// RFC 4122 name-based (version 5) UUID of the drive letter, the host
/// volume's UUID and the drive's host root, so it is the same in every run
/// and every manager while the drive maps to the same host directory.
[[nodiscard]] std::optional<std::string> volume_guid_path_for_drive(capsule::Vfs& vfs,
                                                                    char letter);

struct VolumeGuidPrefix {
    std::string guid;
    std::string_view rest;
};
[[nodiscard]] std::optional<VolumeGuidPrefix> split_volume_guid_path(std::string_view path);

/// The drive whose volume GUID is @p guid ("{...}", hex in either case), or
/// nullopt when no mounted drive has it.
[[nodiscard]] std::optional<char> drive_for_volume_guid(capsule::Vfs& vfs, std::string_view guid);

/// CreateFile's device spelling for a bare volume GUID with no separator.
[[nodiscard]] std::optional<std::string> device_path_for_volume_guid(
    capsule::Vfs& vfs, std::string_view path, u32& error);

/// Mounted drive letters in letter order, each one volume.
[[nodiscard]] std::vector<char> volume_drives(capsule::Vfs& vfs);

/// GetVolumeInformation's view of a volume root.
struct VolumeInformation {
    char drive = 0;
    std::string label;
    std::string filesystem;
    u32 serial = 0;
    u32 max_component_length = 0;
    u32 filesystem_flags = 0;
};

/// Resolve GetVolumeInformation's lpRootPathName (UTF-8; "X:\" or a volume
/// GUID path with its trailing backslash) to the volume, or the Win32 error
/// in @p error (files_ns_probe: "C:" is ERROR_INVALID_NAME, "C:\Windows\"
/// ERROR_DIR_NOT_ROOT, an unmapped "Q:\" ERROR_PATH_NOT_FOUND).
[[nodiscard]] std::optional<VolumeInformation> query_volume_information(
    capsule::Vfs& vfs, std::string_view root, u32& error);

} // namespace vitreo::winapi::kernel32
