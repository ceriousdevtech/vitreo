// SPDX-License-Identifier: LGPL-2.1-only

#include "capsule/vfs/filesystem.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "winapi/system/ntdll/nt_status.hpp"

#include <gtest/gtest.h>

namespace vitreo::winapi::inline ntdll {
namespace {

using capsule::VfsError;
using namespace error_codes;
using namespace nt_status;

TEST(VfsStatus, SharedNativeStatusesUseTheWindowsDosTranslation) {
    const VfsError shared[] = {
        VfsError::None, VfsError::InvalidPath, VfsError::PathNotFound,
        VfsError::FileNotFound, VfsError::PathAlreadyExists,
        VfsError::NotADirectory, VfsError::NotAFile, VfsError::AccessDenied,
        VfsError::SharingViolation, VfsError::InvalidHandle, VfsError::DiskFull,
    };
    for (VfsError error : shared) {
        EXPECT_EQ(vfs_error_to_win32(error, VfsNameCollision::AlreadyExists),
                  rtl_nt_status_to_dos_error(vfs_error_to_ntstatus(error)))
            << vfs_error_to_string(error);
    }
    EXPECT_EQ(vfs_error_to_win32(VfsError::FileNotFound, VfsNameCollision::FileExists),
              ERROR_FILE_NOT_FOUND);
    EXPECT_EQ(vfs_error_to_win32(VfsError::PathNotFound, VfsNameCollision::FileExists),
              ERROR_PATH_NOT_FOUND);
}

TEST(VfsStatus, CreationAndRenameReportTheirOwnCollisionCodes) {
    EXPECT_EQ(vfs_error_to_ntstatus(VfsError::PathAlreadyExists),
              STATUS_OBJECT_NAME_COLLISION);
    EXPECT_EQ(vfs_error_to_win32(VfsError::PathAlreadyExists, VfsNameCollision::FileExists),
              ERROR_FILE_EXISTS);
    EXPECT_EQ(vfs_error_to_win32(VfsError::PathAlreadyExists, VfsNameCollision::AlreadyExists),
              ERROR_ALREADY_EXISTS);
}

TEST(VfsStatus, NativeAndWin32RetainDistinctOverridesAndFallbacks) {
    struct Case {
        VfsError vfs_error;
        u32 status;
        u32 win32_error;
    };
    const Case rows[] = {
        {VfsError::OutOfMemory, STATUS_NO_MEMORY, ERROR_OUTOFMEMORY},
        {VfsError::NotSupported, STATUS_INVALID_DEVICE_REQUEST, ERROR_NOT_SUPPORTED},
        {VfsError::DriveNotMounted, STATUS_INVALID_PARAMETER, ERROR_PATH_NOT_FOUND},
        {VfsError::HandleClosed, STATUS_INVALID_PARAMETER, ERROR_INVALID_HANDLE},
        {VfsError::DirectoryNotEmpty, STATUS_INVALID_PARAMETER, ERROR_DIR_NOT_EMPTY},
        {VfsError::TooManyOpenFiles, STATUS_INVALID_PARAMETER, ERROR_TOO_MANY_OPEN_FILES},
        {VfsError::NotSameDevice, STATUS_INVALID_PARAMETER, ERROR_NOT_SAME_DEVICE},
        {VfsError::LockViolation, STATUS_INVALID_PARAMETER, ERROR_LOCK_VIOLATION},
        {VfsError::NotLocked, STATUS_INVALID_PARAMETER, ERROR_NOT_LOCKED},
        {VfsError::InvalidArgument, STATUS_INVALID_PARAMETER, ERROR_INVALID_PARAMETER},
        {VfsError::IoError, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::ReadError, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::WriteError, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::SeekError, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::EndOfFile, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::DriveAlreadyMounted, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::InvalidDriveLetter, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
        {VfsError::InternalError, STATUS_INVALID_PARAMETER, ERROR_GEN_FAILURE},
    };
    for (const auto& row : rows) {
        SCOPED_TRACE(vfs_error_to_string(row.vfs_error));
        EXPECT_EQ(vfs_error_to_ntstatus(row.vfs_error), row.status);
        EXPECT_EQ(vfs_error_to_win32(row.vfs_error, VfsNameCollision::FileExists),
                  row.win32_error);
    }
}

}  // namespace
}  // namespace vitreo::winapi::ntdll
