// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_security_object.cpp
/// @brief NtQuerySecurityObject / NtSetSecurityObject (and the Zw aliases).
///
/// Contract: Learn NtQuerySecurityObject / NtSetSecurityObject,
/// QuerySecurityAccessMask / SetSecurityAccessMask, and
/// tools/oracle_probe/file_security_probe.c (ntq_* / nts_*, x86 = x64):
///  - the handle must hold READ_CONTROL to read owner, group, DACL or label,
///    ACCESS_SYSTEM_SECURITY to read the SACL; WRITE_DAC to set the DACL,
///    WRITE_OWNER for owner, group or label, ACCESS_SYSTEM_SECURITY for the
///    SACL; otherwise STATUS_ACCESS_DENIED and *LengthNeeded untouched;
///  - Length below the descriptor: STATUS_BUFFER_TOO_SMALL with the size in
///    *LengthNeeded; SecurityInformation 0 returns the bare 20-byte header
///    (control 0x8000);
///  - a set replaces only the selected components; a DACL is stored as
///    given and protected, nothing propagates; an owner the token may not
///    assign is STATUS_INVALID_OWNER.
/// Every other object type goes through winapi/advapi32/security/
/// object_security.hpp (kernel_object_security_probe). For all of them a null
/// descriptor pointer in a set, a null LengthNeeded, and a null buffer with a
/// length are STATUS_ACCESS_VIOLATION before the handle is looked at.

#include "capsule/vfs/vfs.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusInvalidOwner = 0xC000005Au;
constexpr u32 kStatusPrivilegeNotHeld = 0xC0000061u;
constexpr u32 kStatusInvalidAcl = 0xC0000077u;
constexpr u32 kStatusInvalidSecurityDescr = 0xC0000079u;
constexpr u32 kStatusAccessDenied = 0xC0000022u;
constexpr u32 kStatusObjectNameNotFound = 0xC0000034u;
constexpr u32 kStatusUnknownRevision = 0xC0000058u;
constexpr u32 kStatusNoSecurityOnObject = 0xC00000D7u;
constexpr u32 kStatusInvalidLabel = 0xC0000446u;

u32 status_of(u32 win32) {
    switch (win32) {
    case error_codes::ERROR_SUCCESS: return nt_status::STATUS_SUCCESS;
    case 1299u: return kStatusInvalidLabel;
    case 1305u: return kStatusUnknownRevision;
    case 1307u: return kStatusInvalidOwner;
    case 1314u: return kStatusPrivilegeNotHeld;
    case 1336u: return kStatusInvalidAcl;
    case 1338u: return kStatusInvalidSecurityDescr;
    case 1350u: return kStatusNoSecurityOnObject;
    case error_codes::ERROR_INVALID_HANDLE: return nt_status::STATUS_INVALID_HANDLE;
    case error_codes::ERROR_ACCESS_DENIED: return kStatusAccessDenied;
    case error_codes::ERROR_FILE_NOT_FOUND: return kStatusObjectNameNotFound;
    case error_codes::ERROR_NOACCESS: return nt_status::STATUS_ACCESS_VIOLATION;
    default: return nt_status::STATUS_NOT_IMPLEMENTED;
    }
}

struct FileTarget {
    std::string path;
    u32 granted{0};
};

/// The file a handle names, or the status to fail with; nothing when it names
/// an object of another type.
u32 file_target(NtdllExtManager& mgr, Handle handle, std::optional<FileTarget>& target) {
    FileManager* files = mgr.file_manager();
    if (files == nullptr || mgr.vfs() == nullptr || files->security_stubs() == nullptr) {
        return nt_status::STATUS_NOT_IMPLEMENTED;
    }
    HandleTable& handles = files->handle_table();
    if (handles.get_type(handle) != HandleType::File) return nt_status::STATUS_SUCCESS;
    FileTarget& out = target.emplace();
    // CreateFileW handles are kernel32's FileManager's; NtCreateFile /
    // NtOpenFile handles are this manager's. Both are file objects.
    out.path = files->path_for_handle(handle);
    if (out.path.empty()) out.path = mgr.nt_path_for_handle(handle);
    if (out.path.empty()) return nt_status::STATUS_INVALID_HANDLE;
    out.granted = object_access::file_granted_access(handles.get_access(handle),
                                                     HandleAccess::All);
    return nt_status::STATUS_SUCCESS;
}

} // namespace

// NTSTATUS NtQuerySecurityObject(HANDLE Handle, SECURITY_INFORMATION Info,
//   PSECURITY_DESCRIPTOR SecurityDescriptor, ULONG Length,
//   PULONG LengthNeeded) -- stdcall 20.
void ntdll::impl_NtQuerySecurityObject(Marshaler& m, NtdllExtManager& mgr) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info = named_sd::expand_info(m.arg32(1));
    const GuestAddr sd_out = m.arg_ptr(2);
    const u32 length = m.arg32(3);
    const GuestAddr needed_out = m.arg_ptr(4);
    if (needed_out == 0 || (sd_out == 0 && length != 0)) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    std::optional<FileTarget> target;
    if (const u32 st = file_target(mgr, handle, target); st != 0) {
        m.set_return(st);
        return;
    }
    SecurityStubs* stubs = mgr.file_manager()->security_stubs();
    std::vector<u8> sd;
    u32 e = error_codes::ERROR_SUCCESS;
    if (target.has_value()) {
        const u32 need = file_security::query_access_needed(info);
        if ((target->granted & need) != need) {
            m.set_return(kStatusAccessDenied);
            return;
        }
        named_sd::Parts parts;
        e = named_sd::effective_file_sd(*mgr.vfs(), target->path, stubs->principal(), parts);
        if (e == error_codes::ERROR_SUCCESS) sd = named_sd::build_sd(parts, info);
    } else {
        e = object_security::query(*stubs, m.arg(0), info, sd);
    }
    if (e != error_codes::ERROR_SUCCESS) {
        m.set_return(status_of(e));
        return;
    }
    // The pipe file system reports no size once the descriptor fits.
    const bool pipe = mgr.file_manager()->handle_table().get_type(handle) == HandleType::Pipe;
    const u32 needed = pipe && length >= sd.size() ? 0u : static_cast<u32>(sd.size());
    if (m.write_u32(needed_out, needed).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    if (length < sd.size()) {
        m.set_return(nt_status::STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (m.memory().write_bytes(sd_out, sd.data(), sd.size()).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    VITREO_TRACE("[ntdll] NtQuerySecurityObject(\"%s\", info=0x%x) -> %zu bytes\n",
                 target ? target->path.c_str() : "object", info, sd.size());
    m.set_return(nt_status::STATUS_SUCCESS);
}

// NTSTATUS NtSetSecurityObject(HANDLE Handle, SECURITY_INFORMATION Info,
//   PSECURITY_DESCRIPTOR SecurityDescriptor) -- stdcall 12.
void ntdll::impl_NtSetSecurityObject(Marshaler& m, NtdllExtManager& mgr) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info = named_sd::expand_info(m.arg32(1));
    const GuestAddr sd = m.arg_ptr(2);
    if (sd == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    std::optional<FileTarget> target;
    if (const u32 st = file_target(mgr, handle, target); st != 0) {
        m.set_return(st);
        return;
    }
    if (!target.has_value()) {
        const u32 e = object_security::set(m, *mgr.file_manager()->security_stubs(), m.arg(0),
                                           info, sd);
        VITREO_TRACE("[ntdll] NtSetSecurityObject(object, info=0x%x) -> %u\n", info, e);
        m.set_return(status_of(e));
        return;
    }
    const u32 need = file_security::set_access_needed(info);
    if ((target->granted & need) != need) {
        m.set_return(kStatusAccessDenied);
        return;
    }
    const auto revision = m.read_u8(sd);
    if (revision.is_ok() && revision.value() != 1) {
        m.set_return(kStatusUnknownRevision);
        return;
    }
    if ((info & 0x0001FFFFu) == 0) {
        m.set_return(nt_status::STATUS_SUCCESS);
        return;
    }
    named_sd::Parts in;
    if (const u32 e = file_security::capture_descriptor(m, sd, in); e != error_codes::ERROR_SUCCESS) {
        m.set_return(status_of(e));
        return;
    }
    if ((info & named_sd::kDacl) && !in.dacl_present) {
        in.dacl_present = true;
        in.dacl_null = true;
    }
    if ((info & named_sd::kOwner) && in.owner.empty()) {
        m.set_return(kStatusInvalidSecurityDescr);
        return;
    }
    SecurityStubs* stubs = mgr.file_manager()->security_stubs();
    const named_sd::Principal who = stubs->principal();
    const u32 e = named_sd::set_object_file_sd(*mgr.vfs(), target->path, info, in, who);
    if (e == error_codes::ERROR_SUCCESS && (info & named_sd::kDacl)) {
        named_sd::Parts now;
        if (named_sd::effective_file_sd(*mgr.vfs(), target->path, who, now) ==
            error_codes::ERROR_SUCCESS) {
            file_security::note_unenforced(target->path, now, who);
        }
    }
    VITREO_TRACE("[ntdll] NtSetSecurityObject(\"%s\", info=0x%x) -> %u\n",
                 target->path.c_str(), info, e);
    m.set_return(status_of(e));
}

} // namespace vitreo::winapi::ntdll
