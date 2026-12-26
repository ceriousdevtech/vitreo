// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntreadfile_implementation.cpp
/// @brief NtdllExtManager::nt_read_file: the NtReadFile operation on the
///        capsule VFS, including the optional ByteOffset.
///
/// Argument decoding from the guest is in ntreadfile_thunk.cpp.

#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/io/vfs_status.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "capsule/vfs/filesystem.hpp"

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <vector>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// NtReadFile Implementation
// =============================================================================

u32 NtdllExtManager::nt_read_file(
    Handle handle,
    std::span<u8> buffer,
    i64 byte_offset,
    u32& bytes_read)
{
    bytes_read = 0;

    if (!has_file_support()) {
        VITREO_TRACE("[ntdll] NtReadFile: no VFS/HandleTable configured\n");
        return nt_status::STATUS_NOT_IMPLEMENTED;
    }

    // Check handle type
    auto type = m_handles->get_type(handle);
    if (type == HandleType::Invalid) {
        return nt_status::STATUS_INVALID_HANDLE;
    }

    // Look up VFS handle
    const auto mapped_handle = vfs_handle_for(handle);
    if (!mapped_handle.has_value()) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    const capsule::FileHandle vfs_handle = *mapped_handle;

    // At ByteOffset when there is one (byte_offset >= 0). Only a synchronous
    // file object keeps a position (files_core_probe async_ReadFile_ok
    // pointer_after).
    auto result = byte_offset >= 0
        ? m_vfs->read_at(vfs_handle, static_cast<u64>(byte_offset), buffer,
                         file_manager() == nullptr || !file_manager()->is_overlapped_file(handle))
        : m_vfs->read(vfs_handle, buffer);
    if (result.is_err()) {
        return vfs_error_to_ntstatus(result.error());
    }

    bytes_read = static_cast<u32>(result.value());
    debug::read_sha1_update(handle, buffer.data(), bytes_read);

    // Check for end of file
    if (bytes_read == 0 && !buffer.empty()) {
        return nt_status::STATUS_END_OF_FILE;
    }

    return nt_status::STATUS_SUCCESS;
}

} // namespace vitreo::winapi::ntdll
