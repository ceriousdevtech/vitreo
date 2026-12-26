// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntopenfile_thunk.cpp
/// @brief ntdll.dll NtOpenFile export handler.
///
/// Reads OBJECT_ATTRIBUTES from the guest and opens an existing file or
/// directory through NtdllExtManager, then writes the handle and
/// IO_STATUS_BLOCK.

#include "winapi/system/ntdll/io/compat_capture.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/nt_file_open_target.hpp"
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
// NtOpenFile Thunk
// =============================================================================

void ntdll::impl_NtOpenFile(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS NtOpenFile(
    //   PHANDLE            FileHandle,        // arg 0 - out
    //   ACCESS_MASK        DesiredAccess,     // arg 1
    //   POBJECT_ATTRIBUTES ObjectAttributes,  // arg 2
    //   PIO_STATUS_BLOCK   IoStatusBlock,     // arg 3 - out
    //   ULONG              ShareAccess,       // arg 4
    //   ULONG              OpenOptions        // arg 5
    // );

    const GuestAddr handle_ptr      = m.arg_ptr(0);
    const u32 desired_access        = static_cast<u32>(m.arg(1));
    const GuestAddr obj_attr_ptr    = m.arg_ptr(2);
    const GuestAddr io_status_ptr   = m.arg_ptr(3);
    const u32 share_access          = static_cast<u32>(m.arg(4));
    const u32 open_options          = static_cast<u32>(m.arg(5));

    // Validate required pointers
    if (handle_ptr == 0) {
        m.set_return(static_cast<u64>(nt_status::STATUS_INVALID_PARAMETER));
        return;
    }

    std::string path;
    if (const u32 st = read_file_open_target(m, mgr, handle_ptr, obj_attr_ptr, path); st != 0) {
        m.set_return(st);
        return;
    }

    VITREO_TRACE("[ntdll] impl_NtOpenFile: path='%s' access=0x%x opts=0x%x\n",
                path.c_str(), desired_access, open_options);

    // NtOpenFile uses FILE_OPEN disposition (open existing only)
    auto result = mgr.nt_create_file(
        path,
        desired_access,
        0,  // file_attributes - ignored
        share_access,
        nt_file::FILE_OPEN,  // Always FILE_OPEN for NtOpenFile
        open_options
    );

    if (capture::opens_enabled()) {
        capture::record_open("NtOpenFile", path, desired_access, share_access,
                             1 /*FILE_OPEN*/, open_options,
                             static_cast<u64>(result.handle), result.status,
                             m.guest_return_address());
    }
    complete_file_open(m, handle_ptr, io_status_ptr, result);
    m.set_return(static_cast<u64>(result.status));
}

} // namespace vitreo::winapi::ntdll
