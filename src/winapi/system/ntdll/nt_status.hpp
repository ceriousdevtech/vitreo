// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

/// @file nt_status.hpp
/// @brief NTSTATUS values (ntstatus.h) used by the ntdll implementation.

namespace vitreo::winapi {

namespace nt_status {

constexpr u32 STATUS_SUCCESS              = 0x00000000;
constexpr u32 STATUS_INVALID_HANDLE       = 0xC0000008;
constexpr u32 STATUS_INVALID_INFO_CLASS   = 0xC0000003;
constexpr u32 STATUS_BUFFER_TOO_SMALL     = 0xC0000023;
constexpr u32 STATUS_INFO_LENGTH_MISMATCH = 0xC0000004;
constexpr u32 STATUS_DATATYPE_MISALIGNMENT = 0x80000002;

constexpr u32 STATUS_INVALID_PARAMETER     = 0xC000000D;
constexpr u32 STATUS_ACCESS_DENIED         = 0xC0000022;
constexpr u32 STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr u32 STATUS_OBJECT_NAME_INVALID   = 0xC0000033;
constexpr u32 STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003A;
constexpr u32 STATUS_NO_MEMORY             = 0xC0000017;
constexpr u32 STATUS_NOT_IMPLEMENTED       = 0xC0000002;
constexpr u32 STATUS_INVALID_SYSTEM_SERVICE = 0xC000001C;
constexpr u32 STATUS_PROCESS_IS_TERMINATING = 0xC000010A;
constexpr u32 STATUS_SHARING_VIOLATION     = 0xC0000043;
constexpr u32 STATUS_OBJECT_NAME_COLLISION = 0xC0000035;
constexpr u32 STATUS_DISK_FULL             = 0xC000007F;
constexpr u32 STATUS_INVALID_DEVICE_REQUEST = 0xC0000010;
constexpr u32 STATUS_END_OF_FILE           = 0xC0000011;
constexpr u32 STATUS_OBJECT_TYPE_MISMATCH  = 0xC0000024;
constexpr u32 STATUS_ACCESS_VIOLATION      = 0xC0000005;
constexpr u32 STATUS_NO_SUCH_FILE          = 0xC000000F;
constexpr u32 STATUS_BUFFER_OVERFLOW       = 0x80000005;
constexpr u32 STATUS_NO_MORE_FILES         = 0x80000006;
constexpr u32 STATUS_INVALID_PARAMETER_1   = 0xC00000EF;
constexpr u32 STATUS_INVALID_PARAMETER_2   = 0xC00000F0;
constexpr u32 STATUS_INVALID_PARAMETER_3   = 0xC00000F1;
constexpr u32 STATUS_INVALID_FILE_FOR_SECTION = 0xC0000020u;  // ntstatus.h (was typed 0xC000001E)
constexpr u32 STATUS_INVALID_PAGE_PROTECTION  = 0xC0000045u;
constexpr u32 STATUS_NOT_SUPPORTED            = 0xC00000BBu;
constexpr u32 STATUS_DLL_NOT_FOUND            = 0xC0000135u;
constexpr u32 STATUS_PROCEDURE_NOT_FOUND      = 0xC000007Au;
constexpr u32 STATUS_ABANDONED_WAIT_0         = 0x00000080u;
constexpr u32 STATUS_USER_APC                 = 0x000000C0u;
constexpr u32 STATUS_ALERTED                  = 0x00000101u;
constexpr u32 STATUS_TIMEOUT                  = 0x00000102u;
constexpr u32 STATUS_NO_YIELD_PERFORMED       = 0x40000024u;
constexpr u32 STATUS_INVALID_CID              = 0xC000000Bu;

} // namespace nt_status

} // namespace vitreo::winapi
