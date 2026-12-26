// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crt_filesystem.hpp
/// @brief UCRT filesystem API set (api-ms-win-crt-filesystem-l1-1-0)

#include <functional>
#include <string>
#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "winapi/fwd.hpp"

namespace vitreo::capsule { class Vfs; struct FileInfo; }

namespace vitreo::winapi::inline msvcrt {

class CrtMemoryManager;

/// Write a `struct _stat64` (or `_stat64i32`) into guest memory at @p out.
/// Shared with the low-level `_fstat64` in the stdio module.
bool write_crt_stat(Marshaler& m, GuestAddr out, const capsule::FileInfo& info,
                    bool size_is_32bit, bool time_is_32bit, u32 drive_number,
                    bool executable, bool& time_overflow);

bool write_stat64(Marshaler& m, GuestAddr out, const capsule::FileInfo& info,
                  bool size_is_32bit);

/// Build the DllExports for the path-based CRT filesystem functions. Everything
/// here goes through the capsule VFS, so guest paths stay guest paths.
/// @p change_directory, when set, is the process's SetCurrentDirectory:
/// _chdir / _wchdir change the current directory every Win32 API sees
/// (GetCurrentDirectory, relative CreateFile, child processes), not only
/// the capsule VFS's. It returns 0 or a Win32 error.
using CrtChangeDirectory = std::function<u32(const std::string&)>;
DllExports create_crt_filesystem_thunks(capsule::Vfs& vfs,
                                        CrtMemoryManager& memory_manager,
                                        CrtChangeDirectory change_directory = {});

} // namespace vitreo::winapi::msvcrt
