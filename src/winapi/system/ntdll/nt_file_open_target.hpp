// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file nt_file_open_target.hpp
/// @brief The file NtCreateFile / NtOpenFile name, and their output rules.

#include "winapi/system/ntdll/ntdll_ext.hpp"

#include <string>

namespace vitreo::winapi::inline ntdll {

/// Reads ObjectAttributes into the VFS path it names ("C:\..."), resolving a
/// RootDirectory. Returns 0 or the failing status; on WoW64, once the
/// structure and name have been captured, *FileHandle is cleared first.
[[nodiscard]] u32 read_file_open_target(Marshaler& m, NtdllExtManager& mgr,
                                        GuestAddr handle_out, GuestAddr oa,
                                        std::string& path);

/// Writes *FileHandle and the IO_STATUS_BLOCK for a successful open; on
/// failure neither is written, except that WoW64 clears *FileHandle.
void complete_file_open(Marshaler& m, GuestAddr handle_out, GuestAddr io_status,
                        const NtdllExtManager::CreateFileResult& result);

}  // namespace vitreo::winapi::inline ntdll
