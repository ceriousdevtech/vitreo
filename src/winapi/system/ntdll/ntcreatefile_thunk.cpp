// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntcreatefile_thunk.cpp
/// @brief ntdll.dll NtCreateFile export handler.
///
/// Reads OBJECT_ATTRIBUTES / UNICODE_STRING from the guest, calls
/// NtdllExtManager::nt_create_file and writes the handle and IO_STATUS_BLOCK.

#include "winapi/system/ntdll/io/compat_capture.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/error/error.hpp"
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
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <vector>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

// =============================================================================
// NtCreateFile Thunk
// =============================================================================

void ntdll::impl_NtCreateFile(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS NtCreateFile(
    //   PHANDLE            FileHandle,        // arg 0 - out
    //   ACCESS_MASK        DesiredAccess,     // arg 1
    //   POBJECT_ATTRIBUTES ObjectAttributes,  // arg 2
    //   PIO_STATUS_BLOCK   IoStatusBlock,     // arg 3 - out
    //   PLARGE_INTEGER     AllocationSize,    // arg 4 - optional
    //   ULONG              FileAttributes,    // arg 5
    //   ULONG              ShareAccess,       // arg 6
    //   ULONG              CreateDisposition, // arg 7
    //   ULONG              CreateOptions,     // arg 8
    //   PVOID              EaBuffer,          // arg 9 - optional
    //   ULONG              EaLength           // arg 10
    // );

    const GuestAddr handle_ptr      = m.arg_ptr(0);
    const u32 desired_access        = static_cast<u32>(m.arg(1));
    const GuestAddr obj_attr_ptr    = m.arg_ptr(2);
    const GuestAddr io_status_ptr   = m.arg_ptr(3);
    // arg 4 (AllocationSize) - ignored
    const u32 file_attributes       = static_cast<u32>(m.arg(5));
    const u32 share_access          = static_cast<u32>(m.arg(6));
    const u32 create_disposition    = static_cast<u32>(m.arg(7));
    const u32 create_options        = static_cast<u32>(m.arg(8));
    // args 9, 10 (EaBuffer, EaLength) - ignored

    // Validate required pointers
    if (handle_ptr == 0 || io_status_ptr == 0) {
        m.set_return(static_cast<u64>(nt_status::STATUS_INVALID_PARAMETER));
        return;
    }

    std::string path;
    if (const u32 st = read_file_open_target(m, mgr, handle_ptr, obj_attr_ptr, path); st != 0) {
        m.set_return(st);
        return;
    }

    VITREO_TRACE("[ntdll] impl_NtCreateFile: path='%s' access=0x%x disp=%u opts=0x%x\n",
                path.c_str(), desired_access, create_disposition, create_options);

    // ObjectAttributes->SecurityDescriptor (+16 x86, +32 x64): the
    // descriptor a newly created object receives.
    SecurityStubs* const stubs = mgr.file_manager() ? mgr.file_manager()->security_stubs() : nullptr;
    named_sd::Parts supplied_sd;
    bool has_sd = false;
    if (obj_attr_ptr != 0) {
        const auto sd = m.read_ptr(obj_attr_ptr + (m.cpu_is_64bit() ? 32u : 16u));
        if (sd.is_ok() && sd.value() != 0) {
            has_sd = true;
            u32 e = file_security::capture_descriptor(m, static_cast<GuestAddr>(sd.value()),
                                                      supplied_sd);
            if (e == error_codes::ERROR_SUCCESS) e = file_security::precheck_create(stubs, supplied_sd);
            if (e != error_codes::ERROR_SUCCESS) {
                const u32 st = e == 1307u ? 0xC000005Au     // STATUS_INVALID_OWNER
                             : e == 1314u ? 0xC0000061u     // STATUS_PRIVILEGE_NOT_HELD
                             : e == 1336u ? 0xC0000077u     // STATUS_INVALID_ACL
                                          : 0xC0000079u;    // STATUS_INVALID_SECURITY_DESCR
                m.set_return(st);
                return;
            }
        }
    }

    auto result = mgr.nt_create_file(
        path,
        desired_access,
        file_attributes,
        share_access,
        create_disposition,
        create_options
    );
    ipc::ipc_log("NtCreateFile path='%s' access=0x%x disposition=%u options=0x%x -> 0x%08x",
                 path.c_str(), desired_access, create_disposition, create_options, result.status);

    if (has_sd && result.status == 0 && result.information == nt_file::FILE_CREATED &&
        mgr.vfs() != nullptr) {
        (void)file_security::assign_created(stubs, *mgr.vfs(), path,
                                            (create_options & 0x1u) != 0 /*FILE_DIRECTORY_FILE*/,
                                            supplied_sd);
    }
    if (capture::opens_enabled()) {
        capture::record_open("NtCreateFile", path, desired_access, share_access,
                             create_disposition, create_options,
                             static_cast<u64>(result.handle), result.status,
                             m.guest_return_address());
    }
    complete_file_open(m, handle_ptr, io_status_ptr, result);
    m.set_return(static_cast<u64>(result.status));
}

} // namespace vitreo::winapi::ntdll
