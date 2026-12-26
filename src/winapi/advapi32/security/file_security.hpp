// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file file_security.hpp
/// @brief Guest-facing glue of the file and directory security contract:
///        reading caller descriptors and ACLs the way each API family reads
///        them, the creation hook kernel32 / ntdll call, and the handle
///        access rules of NtQuerySecurityObject / NtSetSecurityObject.
///
/// The model itself (storage, inheritance, defaults) is named_sd.

#include <vitreo/common.hpp>

#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/fwd.hpp"

#include <string>
#include <vector>

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::file_security {

/// Read a SECURITY_DESCRIPTOR (absolute or self-relative) supplied to the
/// kernel (CreateFile / NtCreateFile / SetFileSecurity / NtSetSecurityObject):
/// revision 1, every present ACL valid (revision 2..4, AclSize >= 8, its
/// AceCount ACEs inside AclSize). Win32 error: ERROR_INVALID_SECURITY_DESCR,
/// ERROR_INVALID_ACL (file_security_acl_header_probe sfs_zero = 1336),
/// ERROR_NOACCESS.
[[nodiscard]] u32 capture_descriptor(Marshaler& m, GuestAddr sd, named_sd::Parts& out);

/// lpSecurityAttributes->lpSecurityDescriptor, when the caller passed one.
[[nodiscard]] u32 capture_security_attributes(Marshaler& m, GuestAddr sa,
                                              named_sd::Parts& out, bool& present);

/// An ACL argument of Set{Named,}SecurityInfo / Tree*NamedSecurityInfo, read
/// the way aclapi reads it (file_security_acl_header_probe): AclRevision
/// above 4 is ERROR_INVALID_ACL; AclSize is ignored; AceCount ACEs are read
/// one after the other, stopping early at an ACE whose AceSize is below 8.
[[nodiscard]] u32 read_aclapi_acl(Marshaler& m, GuestAddr acl, u8& revision,
                                  std::vector<std::vector<u8>>& aces);

/// Before a create: ERROR_SUCCESS when `supplied` may be assigned.
[[nodiscard]] u32 precheck_create(SecurityStubs* stubs, const named_sd::Parts& supplied);

/// capture_security_attributes + precheck_create: what a create API does
/// with lpSecurityAttributes before it touches the file system.
[[nodiscard]] u32 begin_create(Marshaler& m, GuestAddr sa, SecurityStubs* stubs,
                               named_sd::Parts& supplied, bool& present);

/// After a create that made a new object at `path`: give it `supplied`
/// (merged with what it inherits). Win32 error.
u32 assign_created(SecurityStubs* stubs, capsule::Vfs& vfs, const std::string& path,
                   bool is_directory, const named_sd::Parts& supplied);

/// Before `src` moves to `dst`: NTFS moves the descriptor with the object
/// (file_security_probe "moved" keeps the ACEs it inherited from its old
/// parent), so an object that inherits on demand gets its current
/// descriptor stored first when its parent changes.
void before_move(SecurityStubs* stubs, capsule::Vfs& vfs, const std::string& src,
                 const std::string& dst);

/// The access a file handle must hold to query / set the components in
/// `info` (Learn QuerySecurityAccessMask / SetSecurityAccessMask,
/// file_security_probe ntq_* / nts_*).
[[nodiscard]] u32 query_access_needed(u32 info) noexcept;
[[nodiscard]] u32 set_access_needed(u32 info) noexcept;

/// Say once per process, loudly, that a descriptor just stored denies the
/// caller access Vitreo will not refuse on open.
void note_unenforced(const std::string& path, const named_sd::Parts& parts,
                     const named_sd::Principal& who);

}  // namespace vitreo::winapi::file_security
