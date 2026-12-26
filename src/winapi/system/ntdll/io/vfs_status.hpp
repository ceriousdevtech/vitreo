// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/types.hpp>

namespace vitreo::capsule {
enum class VfsError;
}

namespace vitreo::winapi::inline ntdll {

/// Status reported by the native file API.
[[nodiscard]] u32 vfs_error_to_ntstatus(capsule::VfsError error) noexcept;

/// Error selected when the target already exists. CreateFile(CREATE_NEW)
/// uses FILE_EXISTS. Directory creation and rename use ALREADY_EXISTS.
enum class VfsNameCollision { FileExists, AlreadyExists };

[[nodiscard]] u32 vfs_error_to_win32(capsule::VfsError error,
                                    VfsNameCollision collision) noexcept;

}  // namespace vitreo::winapi::ntdll
