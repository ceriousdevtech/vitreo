// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntclose.cpp
/// @brief ntdll.dll NtClose and the file-handle close bookkeeping.
///
/// NtClose status rules (null, pseudo and protected handles), the
/// delete-on-close disposition, the HandleTable close callback that releases
/// the VFS handle, and dropping directory-enumeration state.

#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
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
// NtClose
// =============================================================================

u32 NtdllExtManager::nt_close(u64 handle) {
    VITREO_TRACE("[ntdll] NtClose(handle=0x%llx)\n",
                 static_cast<unsigned long long>(handle));

    // tools/oracle_probe/nt_debug_services_probe ("close ..."), x64 and
    // WoW64: a null handle and a value that names nothing are
    // STATUS_INVALID_HANDLE (code that looks for a debugger closes such a
    // handle and expects exactly this, with no exception); the pseudo-handles
    // -1, -2 and -3 are STATUS_SUCCESS and close nothing; a handle protected
    // from close is STATUS_HANDLE_NOT_CLOSABLE and stays open.
    constexpr u32 kStatusHandleNotClosable = 0xC0000235u;
    const Handle guest_handle = static_cast<Handle>(handle & 0xFFFFFFFF);
    if (guest_handle == NULL_HANDLE) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    // The same pseudo-handle range CloseHandle accepts (impl_CloseHandle).
    if (guest_handle >= 0xFFFFFFFAu) {
        return nt_status::STATUS_SUCCESS;
    }
    if (synthetic_handles::is_synthetic_range(guest_handle)) {
        u32 flags = 0;
        if (synthetic_handles::get_flags(guest_handle, flags) &&
            (flags & HandleFlags::ProtectFromClose) != 0) {
            return kStatusHandleNotClosable;
        }
        return synthetic_handles::close(guest_handle)
                   ? nt_status::STATUS_SUCCESS
                   : nt_status::STATUS_INVALID_HANDLE;
    }
    if (m_handles == nullptr) {
        return nt_status::STATUS_SUCCESS;
    }
    if (!m_handles->is_valid(guest_handle)) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    if ((m_handles->get_flags(guest_handle) & HandleFlags::ProtectFromClose) != 0) {
        return kStatusHandleNotClosable;
    }
    if (!m_handles->close(guest_handle)) {
        return nt_status::STATUS_INVALID_HANDLE;
    }
    // Unit configurations do not always install RuntimeContext's close
    // callback. Clean up an NT-owned VFS object here if the callback did
    // not already do so.
    if (owns_file_handle(guest_handle)) {
        (void)on_handle_close(guest_handle, HandleType::File);
    }
    return nt_status::STATUS_SUCCESS;
}

bool NtdllExtManager::set_delete_disposition(Handle handle,
                                             bool delete_on_close) {
    std::lock_guard<std::mutex> lock(m_file_state_mutex);
    if (m_handle_paths.find(handle) == m_handle_paths.end()) return false;
    if (delete_on_close) {
        m_delete_pending.insert(handle);
    } else {
        m_delete_pending.erase(handle);
    }
    return true;
}

bool NtdllExtManager::on_handle_close(Handle handle, HandleType type) noexcept {
    if (type != HandleType::File) return false;
    capsule::FileHandle vfs_handle = capsule::INVALID_FILE_HANDLE;
    std::string pending_delete_path;
    {
        std::lock_guard<std::mutex> lock(m_file_state_mutex);
        auto found = m_vfs_handles.find(handle);
        if (found == m_vfs_handles.end()) return false;
        vfs_handle = found->second;
        m_vfs_handles.erase(found);
        m_synchronous_file_handles.erase(handle);
        m_directory_queries.erase(handle);
        auto path_it = m_handle_paths.find(handle);
        if (m_delete_pending.erase(handle) != 0 &&
            path_it != m_handle_paths.end()) {
            pending_delete_path = path_it->second;
        }
        if (path_it != m_handle_paths.end()) m_handle_paths.erase(path_it);
    }
    if (m_vfs != nullptr) {
        (void)m_vfs->close(vfs_handle);
        // Carry out the pending delete only after the descriptor is released:
        // the host refuses to unlink a directory that is still open. Vfs::remove
        // covers files and empty directories, matching the Windows rule that a
        // non-empty directory survives.
        if (!pending_delete_path.empty()) {
            auto removed = m_vfs->remove(pending_delete_path);
            VITREO_TRACE("[ntdll] delete-on-close \"%s\" -> %s\n",
                         pending_delete_path.c_str(),
                         removed.is_ok() ? "removed" : "not removed");
        }
    }
    VITREO_TRACE("[ntdll] closed NT file handle=0x%x vfs=%u\n",
                 handle, vfs_handle);
    return true;
}

bool NtdllExtManager::owns_file_handle(Handle handle) const noexcept {
    std::lock_guard<std::mutex> lock(m_file_state_mutex);
    return m_vfs_handles.contains(handle);
}

void NtdllExtManager::forget_directory_query(Handle handle) noexcept {
    std::lock_guard<std::mutex> lock(m_file_state_mutex);
    m_directory_queries.erase(handle);
}

} // namespace vitreo::winapi::ntdll
