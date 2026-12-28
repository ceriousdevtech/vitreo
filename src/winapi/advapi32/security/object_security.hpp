// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file object_security.hpp
/// @brief The security descriptor of an object reached through a handle:
///        what NtQuerySecurityObject / NtSetSecurityObject do, and with them
///        GetKernelObjectSecurity / SetKernelObjectSecurity.
///
/// Contract: Learn for the four functions, and
/// tools/oracle_probe/kernel_object_security_probe.c (x86 = x64):
///  - processes, threads, tokens and jobs always have a descriptor, with a
///    mandatory label of their creator's level; events, mutexes, semaphores,
///    timers and sections have one only when they are named, and no label
///    until one is set. An object without one reads as an empty descriptor
///    and refuses every set (ERROR_NO_SECURITY_ON_OBJECT);
///  - a set takes an absolute or a self-relative descriptor. A selected DACL
///    or SACL the descriptor does not contain clears that component; a
///    missing owner or group is ERROR_INVALID_SECURITY_DESCR;
///  - the DACL's protected bit comes from the descriptor's own control word,
///    never from the PROTECTED_ / UNPROTECTED_ information bits;
///  - rights are stored mapped to the object type, without bits the type does
///    not have;
///  - a label above the caller's level, or one whose SID is not a label, is
///    ERROR_INVALID_LABEL; label ACEs with unknown policy bits are dropped;
///  - failures are reported in this order: descriptor pointer, handle,
///    access, descriptor contents, owner / group, object without security,
///    label, owner the token may not assign.

#include <vitreo/common.hpp>

#include "winapi/common/object_access.hpp"
#include "winapi/fwd.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <vector>

namespace vitreo::winapi::object_security {

/// The selected components of the object `handle` names, as a self-relative
/// descriptor. Win32 error.
[[nodiscard]] u32 query(SecurityStubs& stubs, u64 handle, u32 info, std::vector<u8>& sd);

/// Replace the components `info` selects with those of the guest descriptor
/// at `sd`. Win32 error.
[[nodiscard]] u32 set(Marshaler& m, SecurityStubs& stubs, u64 handle, u32 info, GuestAddr sd);

/// The rights a handle holds, as the object manager reports them: a handle
/// Vitreo made without a restriction has every right its creation gives it
/// (a section's depend on its page protection).
[[nodiscard]] u32 held_rights(const HandleTable& handles, Handle handle);

/// The access a DuplicateHandle of `source` that asks for `desired` (no
/// DUPLICATE_SAME_ACCESS) grants. Win32 error; `granted` is valid on success.
/// duplicate_handle_access_probe (x86 = x64):
///  - generic rights are mapped, MAXIMUM_ALLOWED and the specific rights the
///    type does not define are dropped, a reserved bit is refused;
///  - rights the source holds are granted without looking at the object;
///  - more than that is refused for files, pipes and registry keys; for every
///    other type the object's descriptor decides, for the whole request, and
///    an object without one grants everything.
[[nodiscard]] u32 duplicate_access(SecurityStubs* stubs, const HandleTable& handles, Handle source,
                                   u32 desired, u32& granted);

/// The object `handle` names was created with `descriptor`. For the types
/// whose objects do not carry their descriptor themselves (jobs).
void adopt(SecurityStubs& stubs, Handle handle, const object_access::Descriptor& descriptor);

/// The handle table object `object` is gone: drop what was set on it, so
/// that a later object at the same address starts with its own defaults.
void forget(const void* object);

/// Every descriptor stored for the objects of @p handles is dropped: the
/// table is going away, and another one may be allocated in its place.
void forget_all(const HandleTable& handles);

}  // namespace vitreo::winapi::object_security
