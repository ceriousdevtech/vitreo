// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/ntdll/io/vfs_status.hpp"

#include "capsule/vfs/filesystem.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/nt_status.hpp"

namespace vitreo::winapi::inline ntdll {

u32 vfs_error_to_ntstatus(capsule::VfsError error) noexcept {
    using capsule::VfsError;
    using namespace nt_status;
    switch (error) {
    case VfsError::None:              return STATUS_SUCCESS;
    case VfsError::PathNotFound:
    case VfsError::NotADirectory:     return STATUS_OBJECT_PATH_NOT_FOUND;
    case VfsError::PathAlreadyExists: return STATUS_OBJECT_NAME_COLLISION;
    case VfsError::InvalidPath:       return STATUS_OBJECT_NAME_INVALID;
    case VfsError::FileNotFound:
    case VfsError::NotAFile:          return STATUS_OBJECT_NAME_NOT_FOUND;
    case VfsError::AccessDenied:      return STATUS_ACCESS_DENIED;
    case VfsError::SharingViolation:  return STATUS_SHARING_VIOLATION;
    case VfsError::InvalidHandle:     return STATUS_INVALID_HANDLE;
    case VfsError::DiskFull:          return STATUS_DISK_FULL;
    case VfsError::OutOfMemory:       return STATUS_NO_MEMORY;
    case VfsError::NotSupported:      return STATUS_INVALID_DEVICE_REQUEST;
    default:                          return STATUS_INVALID_PARAMETER;
    }
}

namespace {

// Windows NTSTATUS-to-DOS measurements in nt_status_to_dos_probe{32,64}.
constexpr u32 STATUS_UNSUCCESSFUL = 0xC0000001u;
constexpr u32 STATUS_FILE_LOCK_CONFLICT = 0xC0000054u;
constexpr u32 STATUS_RANGE_NOT_LOCKED = 0xC000007Eu;
constexpr u32 STATUS_NOT_SAME_DEVICE = 0xC00000D4u;
constexpr u32 STATUS_DIRECTORY_NOT_EMPTY = 0xC0000101u;
constexpr u32 STATUS_TOO_MANY_OPENED_FILES = 0xC000011Fu;

// These rows preserve the Win32 file API's existing answers. For VFS
// errors outside the native-file map, they leave its fallback intact.
u32 vfs_status_for_win32(capsule::VfsError error) noexcept {
    using capsule::VfsError;
    using namespace nt_status;
    switch (error) {
    case VfsError::DriveNotMounted:   return STATUS_OBJECT_PATH_NOT_FOUND;
    case VfsError::HandleClosed:      return STATUS_INVALID_HANDLE;
    case VfsError::DirectoryNotEmpty: return STATUS_DIRECTORY_NOT_EMPTY;
    case VfsError::TooManyOpenFiles:  return STATUS_TOO_MANY_OPENED_FILES;
    case VfsError::NotSameDevice:     return STATUS_NOT_SAME_DEVICE;
    case VfsError::NotSupported:      return STATUS_NOT_SUPPORTED;
    case VfsError::LockViolation:     return STATUS_FILE_LOCK_CONFLICT;
    case VfsError::NotLocked:          return STATUS_RANGE_NOT_LOCKED;
    case VfsError::InvalidArgument:   return STATUS_INVALID_PARAMETER;
    default:
        const u32 status = vfs_error_to_ntstatus(error);
        return status == STATUS_INVALID_PARAMETER ? STATUS_UNSUCCESSFUL : status;
    }
}

}  // namespace

u32 vfs_error_to_win32(capsule::VfsError error,
                       VfsNameCollision collision) noexcept {
    using capsule::VfsError;
    if (error == VfsError::PathAlreadyExists &&
        collision == VfsNameCollision::FileExists) {
        return error_codes::ERROR_FILE_EXISTS;
    }
    if (error == VfsError::OutOfMemory) {
        // The file APIs retain ERROR_OUTOFMEMORY. STATUS_NO_MEMORY maps
        // to ERROR_NOT_ENOUGH_MEMORY in RtlNtStatusToDosError.
        return error_codes::ERROR_OUTOFMEMORY;
    }
    return rtl_nt_status_to_dos_error(vfs_status_for_win32(error));
}

}  // namespace vitreo::winapi::ntdll
