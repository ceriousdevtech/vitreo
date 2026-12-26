// SPDX-License-Identifier: LGPL-2.1-only

/// @file delete_file.cpp
/// @brief DeleteFileA/W.
///
/// FileOpsManager's path-based delete (delete_file_common) over the capsule
/// VFS.

#include "winapi/kernel32/filesystem/file_ops.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "ipc/ipc_gate.hpp"
#include "core/base/diag_switches.hpp"

#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// DeleteFile
// =============================================================================

void FileOpsManager::delete_file_common(Marshaler& m, bool wide) {
    // BOOL DeleteFileA/W(LPCSTR/W lpFileName)
    //
    // One implementation for both variants: they previously carried separate
    // copies of the VfsError -> Win32 mapping and had already drifted apart,
    // with the wide form collapsing PathNotFound onto ERROR_FILE_NOT_FOUND.
    const char* api = wide ? "DeleteFileW" : "DeleteFileA";
    static const bool diag = switches::diag::file_diag.enabled();

    auto path_res = wide ? m.read_wide_string(m.arg_ptr(0))
                         : m.read_ansi_string(m.arg_ptr(0));
    if (path_res.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        if (diag) {
            std::fprintf(stderr, "[filediag] %s: unreadable path pointer\n", api);
        }
        m.set_return(0);
        return;
    }
    const std::string& path = path_res.value();

    // Windows DeleteFile removes files and file symlinks only. A directory
    // (including a directory reparse point / symlink-to-dir) fails with
    // ERROR_ACCESS_DENIED -- RemoveDirectory removes those (Windows
    // symlink_find2: DeleteFileW_linkdir err=5, RemoveDirectoryW ok).
    // Use lstat so a file symlink is not confused with its target.
    auto info = m_vfs.lstat(path);
    const bool is_dir = info.is_ok() &&
        capsule::has_attribute(info.value().attributes,
                               capsule::FileAttributes::Directory);

    if (diag) {
        // Report the parent's existence separately: it is what decides
        // FILE_NOT_FOUND vs PATH_NOT_FOUND, so it must be visible when the
        // guest's error code looks wrong.
        std::string parent = path;
        auto slash = parent.find_last_of("\\/");
        parent = (slash == std::string::npos) ? std::string() : parent.substr(0, slash);
        const bool parent_ok = parent.empty() || m_vfs.stat(parent).is_ok();
        std::fprintf(stderr,
            "[filediag] %s path='%s' stat=%s is_dir=%d parent='%s' parent_exists=%d\n",
            api, path.c_str(), info.is_ok() ? "ok" : "err",
            is_dir ? 1 : 0, parent.c_str(), parent_ok ? 1 : 0);
    }

    if (is_dir) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        VITREO_TRACE("[file_ops] %s(%s) -> FALSE (is a directory)\n", api, path.c_str());
        if (diag) {
            std::fprintf(stderr, "[filediag] %s -> FALSE last_error=5 (directory)\n", api);
        }
        m.set_return(0);
        return;
    }

    auto r = m_vfs.remove(path);
    const bool ok = r.is_ok();
    if (ok) {
    } else {
        // Single shared table (winapi/kernel32/file.hpp) -- notably it keeps
        // PathNotFound (ERROR_PATH_NOT_FOUND) distinct from FileNotFound
        // (ERROR_FILE_NOT_FOUND).
        set_last_error(vfs_error_to_win32(r.error()));
    }
    if (diag) {
        std::fprintf(stderr, "[filediag] %s -> %s vfs_err=%s last_error=%u\n",
                     api, ok ? "TRUE" : "FALSE",
                     ok ? "none" : capsule::vfs_error_to_string(r.error()),
                     get_last_error());
    }
    VITREO_TRACE("[file_ops] %s(%s) -> %s (last_error=%u)\n",
                 api, path.c_str(), ok ? "TRUE" : "FALSE", get_last_error());
    m.set_return(ok ? 1 : 0);
}

void FileOpsManager::impl_DeleteFileW(Marshaler& m) {
    delete_file_common(m, /*wide=*/true);
}

void FileOpsManager::impl_DeleteFileA(Marshaler& m) {
    delete_file_common(m, /*wide=*/false);
}

} // namespace vitreo::winapi::kernel32
