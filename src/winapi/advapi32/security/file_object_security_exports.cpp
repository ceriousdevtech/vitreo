// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_object_security_exports.cpp
/// @brief advapi32 string-SD conversion and file / kernel-object security exports:
/// ConvertStringSecurityDescriptorToSecurityDescriptorA/W, GetFileSecurityA/W,
/// GetKernelObjectSecurity and SetKernelObjectSecurity.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

/// What the file and kernel-object security exports reach: the security
/// stubs (they outlive the registry) and the capsule VFS pointer the
/// registration received (held by value).
struct FileObjectSecurityCtx {
    SecurityStubs& stubs;
    capsule::Vfs* vfs;
};

// -----------------------------------------------------------------
// Service Control Manager -- Wide / Ex variants (default-fail stubs)
// -----------------------------------------------------------------

// -----------------------------------------------------------------
// Security descriptor / SID helper stubs
// -----------------------------------------------------------------

// BOOL ConvertStringSecurityDescriptorToSecurityDescriptor{A,W}(
//     LPCTSTR StringSD, DWORD Revision, PSECURITY_DESCRIPTOR* SD, PULONG SDSize)
// 4 args, stdcall_bytes=16. A real SDDL parser (sddl.cpp); every rule and
// error code is measured by tools/oracle_probe/advapi_sddl_probe.c.
//  - NULL string / NULL out -> ERROR_INVALID_PARAMETER, before
//    Revision != SDDL_REVISION_1 -> ERROR_UNKNOWN_REVISION; neither
//    touches the outputs.
//  - Past those checks *SDSize is zeroed; on failure *SD is untouched.
//  - Success: a self-relative SD from LocalAlloc(LMEM_FIXED, size) and
//    last error ERROR_SUCCESS (probe: 0xDEAD -> 0).
void string_sd_to_sd(Marshaler& m, bool wide, SecurityStubs& stubs) {
    constexpr u32 ERROR_UNKNOWN_REVISION = 1305;
    const GuestAddr str_sd = m.arg_ptr(0);
    const u32 revision = m.arg32(1);
    const GuestAddr out_sd = m.arg_ptr(2);
    const GuestAddr out_size = m.arg_ptr(3);
    if (str_sd == 0 || out_sd == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (revision != 1) {
        set_last_error(ERROR_UNKNOWN_REVISION);
        m.set_return(0);
        return;
    }
    if (out_size != 0) (void)m.write_u32(out_size, 0);
    auto text = wide ? m.read_wide_string(str_sd) : m.read_ansi_string(str_sd);
    if (text.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    std::vector<u8> sd;
    if (const u32 err = sddl::string_to_sd(text.value(), sd); err != 0) {
        VITREO_TRACE("[advapi32] ConvertStringSecurityDescriptorToSecurityDescriptor%c"
                     "(\"%s\") -> FALSE %u\n", wide ? 'W' : 'A',
                     text.value().c_str(), err);
        set_last_error(err);
        m.set_return(0);
        return;
    }
    const GuestAddr block = stubs.alloc_local_memory(static_cast<u32>(sd.size()));
    if (block == 0) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        m.set_return(0);
        return;
    }
    if (m.memory().write_bytes(block, sd.data(), sd.size()).is_err() ||
        m.write_ptr(out_sd, block).is_err()) {
        stubs.free_local_memory(block);
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    if (out_size != 0) (void)m.write_u32(out_size, static_cast<u32>(sd.size()));
    VITREO_TRACE("[advapi32] ConvertStringSecurityDescriptorToSecurityDescriptor%c"
                 "(\"%s\") -> TRUE sd=0x%llx size=%zu\n", wide ? 'W' : 'A',
                 text.value().c_str(), static_cast<unsigned long long>(block),
                 sd.size());
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

void advapi32_ConvertStringSecurityDescriptorToSecurityDescriptorA(Marshaler& m, FileObjectSecurityCtx& c) { string_sd_to_sd(m, false, c.stubs); }

void advapi32_ConvertStringSecurityDescriptorToSecurityDescriptorW(Marshaler& m, FileObjectSecurityCtx& c) { string_sd_to_sd(m, true, c.stubs); }

// BOOL GetFileSecurityA/W(LPCTSTR lpFileName,
//                         SECURITY_INFORMATION RequestedInformation,
//                         PSECURITY_DESCRIPTOR pSecurityDescriptor,
//                         DWORD nLength, LPDWORD lpnLengthNeeded)
// 5 args, stdcall_bytes=20.
//
// The descriptor is the object's (named_sd: stored, default tree, or
// inherited), exactly what GetNamedSecurityInfoW reports, with only the
// requested components (file_security_probe gfs_*, x86 = x64):
//  - SecurityInformation 0 -> ERROR_ACCESS_DENIED, *lpnLengthNeeded untouched
//    (gfs_none);
//  - a missing object -> ERROR_FILE_NOT_FOUND, untouched (gfs_missing);
//  - the audit SACL needs SeSecurityPrivilege: ERROR_PRIVILEGE_NOT_HELD,
//    untouched (gfs_sacl, limited token); the label does not (gfs_label);
//  - too small -> ERROR_INSUFFICIENT_BUFFER with the size (gfs_f: 0x7a);
//  - success leaves the last error alone (err=dead).
void get_file_security(Marshaler& m, bool ansi, capsule::Vfs* const vfs,
                       SecurityStubs* const stubs) {
    GuestAddr name_ptr = m.arg_ptr(0);
    u32       req_info = static_cast<u32>(m.arg(1));
    GuestAddr sd_ptr   = m.arg_ptr(2);
    u32       n_length = static_cast<u32>(m.arg(3));
    GuestAddr needed_p = m.arg_ptr(4);

    // lpnLengthNeeded is not optional on Windows.
    if (name_ptr == 0 || needed_p == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto name_result = ansi
        ? m.read_ansi_string(name_ptr)
        : m.read_wide_string(name_ptr);
    if (!name_result.is_ok()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const std::string path = ansi ? capsule::ansi_to_utf8(name_result.value())
                                  : name_result.value();
    if (vfs == nullptr || stubs == nullptr) {
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        m.set_return(0);
        return;
    }
    if (!vfs->stat(path).is_ok()) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    const u32 info = named_sd::expand_info(req_info);
    if ((info & 0x0001FFFFu) == 0) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    const named_sd::Principal who = stubs->principal();
    if ((info & named_sd::kSacl) != 0 && !who.has_security_privilege) {
        set_last_error(1314u); // ERROR_PRIVILEGE_NOT_HELD
        m.set_return(0);
        return;
    }
    named_sd::Parts parts;
    if (const u32 e = named_sd::effective_file_sd(*vfs, path, who, parts);
        e != error_codes::ERROR_SUCCESS) {
        set_last_error(e);
        m.set_return(0);
        return;
    }
    const std::vector<u8> descriptor = named_sd::build_sd(parts, info);
    const u32 sd_size = static_cast<u32>(descriptor.size());
    (void)m.write_u32(needed_p, sd_size);
    if (sd_ptr == 0 || n_length < sd_size) {
        VITREO_TRACE(
            "[advapi32] GetFileSecurity%c(\"%s\" info=0x%x)"
            " -> FALSE need=%u have=%u\n",
            ansi ? 'A' : 'W', path.c_str(), req_info, sd_size,
            n_length);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }
    if (m.memory().write_bytes(sd_ptr, descriptor.data(),
                               descriptor.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    VITREO_TRACE(
        "[advapi32] GetFileSecurity%c(\"%s\" info=0x%x)"
        " -> TRUE size=%u\n",
        ansi ? 'A' : 'W', path.c_str(), req_info, sd_size);
    m.set_return(1);
}

void advapi32_GetFileSecurityA(Marshaler& m, FileObjectSecurityCtx& c) { get_file_security(m, true, c.vfs, &c.stubs); }

void advapi32_GetFileSecurityW(Marshaler& m, FileObjectSecurityCtx& c) { get_file_security(m, false, c.vfs, &c.stubs); }

// BOOL GetKernelObjectSecurity(HANDLE Handle,
//     SECURITY_INFORMATION RequestedInformation,
//     PSECURITY_DESCRIPTOR pSecurityDescriptor,
//     DWORD nLength, LPDWORD lpnLengthNeeded)
// 5 args, stdcall_bytes=20.
//
// Per Microsoft Learn (securitybaseapi.h): returns a self-relative copy of
// the security descriptor protecting a kernel object. Callers resolve it
// with GetProcAddress; a missing export is fatal (intentional UD2,
// STATUS_ILLEGAL_INSTRUCTION 0xc000001d).
//
// NtQuerySecurityObject on the handle (object_security.hpp), measured in
// tools/oracle_probe/kernel_object_security_probe.c: a null lpnLengthNeeded,
// or a null buffer with a length, is ERROR_NOACCESS before the handle is
// looked at; a failure leaves *lpnLengthNeeded alone except for the buffer
// size it asks for; success leaves the last error alone.
void advapi32_GetKernelObjectSecurity(Marshaler& m, FileObjectSecurityCtx& c) {
    SecurityStubs& stubs = c.stubs;
    const u32 info = m.arg32(1);
    const GuestAddr sd_out = m.arg_ptr(2);
    const u32 length = m.arg32(3);
    const GuestAddr needed_out = m.arg_ptr(4);
    auto fail = [&m](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (needed_out == 0 || (sd_out == 0 && length != 0)) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    std::vector<u8> sd;
    if (const u32 e = object_security::query(stubs, m.arg(0), info, sd);
        e != error_codes::ERROR_SUCCESS) {
        return fail(e);
    }
    const bool fits = length >= sd.size();
    // The pipe file system reports no size once the descriptor fits.
    const HandleType type = stubs.handle_table().get_type(static_cast<Handle>(m.arg(0)));
    const u32 needed = fits && type == HandleType::Pipe ? 0u : static_cast<u32>(sd.size());
    if (m.write_u32(needed_out, needed).is_err()) return fail(error_codes::ERROR_NOACCESS);
    if (!fits) return fail(error_codes::ERROR_INSUFFICIENT_BUFFER);
    if (m.memory().write_bytes(sd_out, sd.data(), sd.size()).is_err()) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    m.set_return(1);
}

// BOOL SetKernelObjectSecurity(HANDLE Handle,
//     SECURITY_INFORMATION SecurityInformation,
//     PSECURITY_DESCRIPTOR SecurityDescriptor)
// 3 args, stdcall_bytes=12.
//
// NtSetSecurityObject on the handle (object_security.hpp). Success leaves the
// last error alone.
void advapi32_SetKernelObjectSecurity(Marshaler& m, FileObjectSecurityCtx& c) {
    const u32 e = object_security::set(m, c.stubs, m.arg(0), m.arg32(1), m.arg_ptr(2));
    if (e != error_codes::ERROR_SUCCESS) set_last_error(e);
    m.set_return(e == error_codes::ERROR_SUCCESS ? 1 : 0);
}

constexpr ExportRow<FileObjectSecurityCtx> kFileObjectSecurityExports[] = {
    row<FileObjectSecurityCtx, advapi32_ConvertStringSecurityDescriptorToSecurityDescriptorA>("ConvertStringSecurityDescriptorToSecurityDescriptorA", 0, 16),
    row<FileObjectSecurityCtx, advapi32_ConvertStringSecurityDescriptorToSecurityDescriptorW>("ConvertStringSecurityDescriptorToSecurityDescriptorW", 65, 16),
    row<FileObjectSecurityCtx, advapi32_GetFileSecurityA>("GetFileSecurityA", 0, 20),
    row<FileObjectSecurityCtx, advapi32_GetFileSecurityW>("GetFileSecurityW", 0, 20),
    row<FileObjectSecurityCtx, advapi32_GetKernelObjectSecurity>("GetKernelObjectSecurity", 0, 20),
    row<FileObjectSecurityCtx, advapi32_SetKernelObjectSecurity>("SetKernelObjectSecurity", 0, 12),
};

}  // namespace

/// Registers ConvertStringSecurityDescriptorToSecurityDescriptorA/W,
/// GetFileSecurityA/W, GetKernelObjectSecurity, SetKernelObjectSecurity.
void add_file_object_security_exports(DllExports& exports,
                                      SecurityStubs& stubs,
                                      capsule::Vfs* vfs) {
    auto ctx = std::make_shared<FileObjectSecurityCtx>(
        FileObjectSecurityCtx{stubs, vfs});
    append_rows(exports, kFileObjectSecurityExports, std::move(ctx));
}

} // namespace vitreo::winapi::advapi32
