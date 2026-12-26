// SPDX-License-Identifier: LGPL-2.1-only

/// @file disk.cpp
/// @brief GetDiskFreeSpaceW.
///
/// The wide form of GetDiskFreeSpace. It shares get_disk_free_space with
/// GetDiskFreeSpaceA (filesystem/directory_disk.cpp); only the path's encoding
/// differs.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win_path.hpp"

#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>


namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// Disk
// =============================================================================

void Kernel32ExtManager::impl_GetDiskFreeSpaceW(Marshaler& m) {
    // Same contract as GetDiskFreeSpaceA (directory_disk.cpp
    // get_disk_free_space); only the path's encoding differs.
    const GuestAddr path_ptr = m.arg_ptr(0);
    if (path_ptr == 0) {
        get_disk_free_space(m, nullptr);
        return;
    }
    auto value = m.read_wide_string(path_ptr);
    if (value.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    get_disk_free_space(m, &value.value());
}

} // namespace vitreo::winapi::kernel32
