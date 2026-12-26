// SPDX-License-Identifier: LGPL-2.1-only

/// @file rtl_security.cpp
/// @brief The Rtl security-descriptor, ACL and SID routines and the Rtl
///        address-wait routines.
///
/// Contract: Learn (wdm.h / ntifs.h: RtlCreateSecurityDescriptor,
/// RtlCreateAcl, RtlAddAccessAllowedAce(Ex), RtlAddAccessDeniedAce(Ex),
/// RtlGetAce, RtlFirstFreeAce, RtlGet/Set{Dacl,Owner,Group,Control}
/// SecurityDescriptor, RtlAbsoluteToSelfRelativeSD, RtlCopySid, RtlEqualSid,
/// RtlEqualPrefixSid, RtlLengthSid, RtlInitializeSid, RtlIdentifierAuthoritySid,
/// RtlSubAuthoritySid, RtlSubAuthorityCountSid, RtlConvertSidToUnicodeString,
/// RtlWaitOnAddress, RtlWakeAddressSingle/All). Where the Rtl routine is the
/// body of an advapi32 function with the same arguments, both run the same
/// code (advapi32/security/acl_api.cpp, measured by its probes) and the Win32
/// error becomes the NTSTATUS behind it; the Rtl forms never touch the last
/// error. The BOOLEAN-taking and -returning forms are implemented here on
/// the SECURITY_DESCRIPTOR layout (absolute: Revision, Sbz1, Control, then
/// Owner, Group, Sacl, Dacl pointers; self-relative, SE_SELF_RELATIVE:
/// 32-bit offsets).

#include "winapi/advapi32/security/rtl_security_bridge.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/common/locally_unique_id.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"

#include <string>

namespace vitreo::winapi::inline ntdll {

namespace {

using advapi32::SecurityStubs;

constexpr u32 kStatusUnknownRevision = 0xC0000058u;
constexpr u32 kStatusInvalidSecurityDescr = 0xC0000079u;
constexpr u32 kStatusInvalidSid = 0xC0000078u;
constexpr u32 kStatusInvalidAcl = 0xC0000077u;
constexpr u32 kStatusBufferOverflow = 0x80000005u;
constexpr u16 kSeOwnerDefaulted = 0x0001;
constexpr u16 kSeGroupDefaulted = 0x0002;
constexpr u16 kSeDaclPresent = 0x0004;
constexpr u16 kSeDaclDefaulted = 0x0008;
constexpr u16 kSeSelfRelative = 0x8000;

/// The NTSTATUS behind a Win32 error: the candidate RtlNtStatusToDosError
/// maps to it.
u32 status_for(u32 error) {
    static constexpr u32 kCandidates[] = {
        0xC0000023u, 0xC000000Du, 0xC0000058u, 0xC0000059u, 0xC0000077u, 0xC0000078u,
        0xC0000079u, 0xC0000099u, 0xC0000005u, 0xC0000017u, 0xC00000E7u, 0xC0000061u,
        0xC00000BBu, 0xC0000004u, 0xC0000022u};
    for (const u32 status : kCandidates) {
        if (rtl_nt_status_to_dos_error(status) == error) return status;
    }
    return 0xC0000001u;  // STATUS_UNSUCCESSFUL
}

/// Run the advapi32 body, return its NTSTATUS, keep the last error.
void bridged(Marshaler& m, void (*body)(Marshaler&)) {
    const u32 saved = get_last_error();
    set_last_error(0);
    body(m);
    const bool ok = m.return_value() != 0;
    const u32 error = get_last_error();
    set_last_error(saved);
    m.set_return(ok ? nt_status::STATUS_SUCCESS : status_for(error));
}

template <void (*Body)(Marshaler&)>
void bridge(Marshaler& m) {
    bridged(m, Body);
}

u32 pointer_size(const Marshaler& m) { return m.cpu_is_64bit() ? 8u : 4u; }

/// Field @p index (0 Owner, 1 Group, 2 Sacl, 3 Dacl) of a descriptor.
GuestAddr sd_field(Marshaler& m, GuestAddr sd, u16 control, u32 index) {
    if ((control & kSeSelfRelative) != 0) {
        const u32 offset = m.read_u32(sd + 4 + index * 4).value_or(0);
        return offset == 0 ? 0 : sd + offset;
    }
    const u32 ptr = pointer_size(m);
    const GuestAddr slot = sd + (ptr == 8 ? 8u : 4u) + index * ptr;
    return ptr == 8 ? m.read_u64(slot).value_or(0) : m.read_u32(slot).value_or(0);
}

/// Revision 1 and readable: the control word, or the status.
u32 read_sd(Marshaler& m, GuestAddr sd, u16& control) {
    const auto revision = m.read_u8(sd);
    const auto value = m.read_u16(sd + 2);
    if (sd == 0 || revision.is_err() || value.is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
    if (revision.value() != 1) return kStatusUnknownRevision;
    control = value.value();
    return nt_status::STATUS_SUCCESS;
}

// NTSTATUS RtlGetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR,
//     PBOOLEAN DaclPresent, PACL* Dacl, PBOOLEAN DaclDefaulted)
void RtlGetDaclSecurityDescriptor(Marshaler& m) {
    const GuestAddr sd = m.arg_ptr(0);
    u16 control = 0;
    if (const u32 st = read_sd(m, sd, control); st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    const bool present = (control & kSeDaclPresent) != 0;
    (void)m.write_u8(m.arg_ptr(1), present ? 1 : 0);
    if (present) {
        (void)m.write_ptr(m.arg_ptr(2), sd_field(m, sd, control, 3));
        (void)m.write_u8(m.arg_ptr(3), (control & kSeDaclDefaulted) != 0 ? 1 : 0);
    }
    m.set_return(nt_status::STATUS_SUCCESS);
}

/// RtlGetOwnerSecurityDescriptor / RtlGetGroupSecurityDescriptor
/// (PSECURITY_DESCRIPTOR, PSID*, PBOOLEAN Defaulted).
void get_principal(Marshaler& m, bool owner) {
    const GuestAddr sd = m.arg_ptr(0);
    u16 control = 0;
    if (const u32 st = read_sd(m, sd, control); st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    (void)m.write_ptr(m.arg_ptr(1), sd_field(m, sd, control, owner ? 0 : 1));
    const u16 bit = owner ? kSeOwnerDefaulted : kSeGroupDefaulted;
    (void)m.write_u8(m.arg_ptr(2), (control & bit) != 0 ? 1 : 0);
    m.set_return(nt_status::STATUS_SUCCESS);
}
void RtlGetOwnerSecurityDescriptor(Marshaler& m) { get_principal(m, true); }
void RtlGetGroupSecurityDescriptor(Marshaler& m) { get_principal(m, false); }

// NTSTATUS RtlGetControlSecurityDescriptor(PSECURITY_DESCRIPTOR,
//     PSECURITY_DESCRIPTOR_CONTROL Control, PULONG Revision)
void RtlGetControlSecurityDescriptor(Marshaler& m) {
    const GuestAddr sd = m.arg_ptr(0);
    const auto revision = m.read_u8(sd);
    const auto control = m.read_u16(sd + 2);
    if (sd == 0 || revision.is_err() || control.is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    (void)m.write_u32(m.arg_ptr(2), revision.value());
    if (revision.value() != 1) {
        m.set_return(kStatusUnknownRevision);
        return;
    }
    (void)m.write_u16(m.arg_ptr(1), control.value());
    m.set_return(nt_status::STATUS_SUCCESS);
}

/// RtlSetDaclSecurityDescriptor(SD, BOOLEAN Present, PACL, BOOLEAN Defaulted)
/// and RtlSet{Owner,Group}SecurityDescriptor(SD, PSID, BOOLEAN Defaulted):
/// absolute descriptors only (STATUS_INVALID_SECURITY_DESCR otherwise).
u32 writable_sd(Marshaler& m, GuestAddr sd, u16& control) {
    if (const u32 st = read_sd(m, sd, control); st != nt_status::STATUS_SUCCESS) return st;
    if ((control & kSeSelfRelative) != 0) return kStatusInvalidSecurityDescr;
    return nt_status::STATUS_SUCCESS;
}

void set_field(Marshaler& m, GuestAddr sd, u32 index, GuestAddr value) {
    const u32 ptr = pointer_size(m);
    (void)m.write_ptr(sd + (ptr == 8 ? 8u : 4u) + index * ptr, value);
}

void RtlSetDaclSecurityDescriptor(Marshaler& m) {
    const GuestAddr sd = m.arg_ptr(0);
    const bool present = (m.arg(1) & 0xFFu) != 0;
    const GuestAddr acl = m.arg_ptr(2);
    const bool defaulted = (m.arg(3) & 0xFFu) != 0;
    u16 control = 0;
    if (const u32 st = writable_sd(m, sd, control); st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    control = static_cast<u16>(control & ~(kSeDaclPresent | kSeDaclDefaulted));
    if (present) {
        control |= kSeDaclPresent;
        if (defaulted) control |= kSeDaclDefaulted;
        set_field(m, sd, 3, acl);
    } else {
        set_field(m, sd, 3, 0);
    }
    (void)m.write_u16(sd + 2, control);
    m.set_return(nt_status::STATUS_SUCCESS);
}

void set_principal(Marshaler& m, bool owner) {
    const GuestAddr sd = m.arg_ptr(0);
    const GuestAddr sid = m.arg_ptr(1);
    const bool defaulted = (m.arg(2) & 0xFFu) != 0;
    u16 control = 0;
    if (const u32 st = writable_sd(m, sd, control); st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    const u16 bit = owner ? kSeOwnerDefaulted : kSeGroupDefaulted;
    control = static_cast<u16>(defaulted ? (control | bit) : (control & ~bit));
    set_field(m, sd, owner ? 0 : 1, sid);
    (void)m.write_u16(sd + 2, control);
    m.set_return(nt_status::STATUS_SUCCESS);
}
void RtlSetOwnerSecurityDescriptor(Marshaler& m) { set_principal(m, true); }
void RtlSetGroupSecurityDescriptor(Marshaler& m) { set_principal(m, false); }

/// ACL header: AclRevision 2..4, AclSize, AceCount; ACEs walked by AceSize.
bool acl_header(Marshaler& m, GuestAddr acl, u16& size, u16& count) {
    const auto revision = m.read_u8(acl);
    const auto s = m.read_u16(acl + 2);
    const auto c = m.read_u16(acl + 4);
    if (acl == 0 || revision.is_err() || s.is_err() || c.is_err()) return false;
    if (revision.value() < 2 || revision.value() > 4 || s.value() < 8) return false;
    size = s.value();
    count = c.value();
    return true;
}

// NTSTATUS RtlGetAce(PACL, ULONG AceIndex, PVOID* Ace)
void RtlGetAce(Marshaler& m) {
    const GuestAddr acl = m.arg_ptr(0);
    const u32 index = static_cast<u32>(m.arg(1));
    u16 size = 0, count = 0;
    if (!acl_header(m, acl, size, count)) {
        m.set_return(kStatusInvalidAcl);
        return;
    }
    if (index >= count) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    GuestAddr ace = acl + 8;
    for (u32 i = 0; i < index; ++i) {
        const u16 ace_size = m.read_u16(ace + 2).value_or(0);
        if (ace_size < 4 || ace + ace_size > acl + size) {
            m.set_return(kStatusInvalidAcl);
            return;
        }
        ace += ace_size;
    }
    if (ace + 4 > acl + size) {
        m.set_return(kStatusInvalidAcl);
        return;
    }
    (void)m.write_ptr(m.arg_ptr(2), ace);
    m.set_return(nt_status::STATUS_SUCCESS);
}

// BOOLEAN RtlFirstFreeAce(PACL, PVOID* FirstFree): FALSE for an ACL whose
// ACEs overrun it; *FirstFree is NULL when the ACEs fill it exactly.
void RtlFirstFreeAce(Marshaler& m) {
    const GuestAddr acl = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    u16 size = 0, count = 0;
    (void)m.write_ptr(out, 0);
    if (!acl_header(m, acl, size, count)) {
        m.set_return(0);
        return;
    }
    GuestAddr ace = acl + 8;
    for (u32 i = 0; i < count; ++i) {
        const u16 ace_size = m.read_u16(ace + 2).value_or(0);
        if (ace_size < 4 || ace + ace_size > acl + size) {
            m.set_return(0);
            return;
        }
        ace += ace_size;
    }
    if (ace < acl + size) (void)m.write_ptr(out, ace);
    m.set_return(1);
}

// NTSTATUS RtlCopySid(ULONG DestinationSidLength, PSID Destination, PSID Source)
void RtlCopySid(Marshaler& m) {
    const u32 error = SecurityStubs::copy_sid(m, static_cast<u32>(m.arg(0)), m.arg_ptr(1),
                                              m.arg_ptr(2));
    m.set_return(error == 0 ? nt_status::STATUS_SUCCESS : status_for(error));
}

// BOOLEAN RtlEqualSid(PSID, PSID)
void RtlEqualSid(Marshaler& m) {
    m.set_return(SecurityStubs::equal_sid(m, m.arg_ptr(0), m.arg_ptr(1)) != 0 ? 1 : 0);
}

// BOOLEAN RtlEqualPrefixSid(PSID, PSID): revision, authority and all but
// the last sub-authority.
void RtlEqualPrefixSid(Marshaler& m) {
    const GuestAddr a = m.arg_ptr(0);
    const GuestAddr b = m.arg_ptr(1);
    const auto ca = m.read_u8(a + 1);
    const auto cb = m.read_u8(b + 1);
    if (ca.is_err() || cb.is_err() || ca.value() != cb.value()) {
        m.set_return(0);
        return;
    }
    const u32 count = ca.value();
    const u32 bytes = 8 + 4 * (count == 0 ? 0 : count - 1);
    for (u32 i = 0; i < bytes; ++i) {
        if (m.read_u8(a + i).value_or(0) != m.read_u8(b + i).value_or(1)) {
            m.set_return(0);
            return;
        }
    }
    m.set_return(1);
}

// ULONG RtlLengthSid(PSID)
void RtlLengthSid(Marshaler& m) { m.set_return(SecurityStubs::get_length_sid(m, m.arg_ptr(0))); }

// NTSTATUS RtlInitializeSid(PSID, PSID_IDENTIFIER_AUTHORITY, UCHAR Count)
void RtlInitializeSid(Marshaler& m) {
    const u8 count = static_cast<u8>(m.arg(2));
    if (count > 15) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    m.set_return(SecurityStubs::initialize_sid(m, m.arg_ptr(0), m.arg_ptr(1), count) != 0
                     ? nt_status::STATUS_SUCCESS
                     : nt_status::STATUS_ACCESS_VIOLATION);
}

// PSID_IDENTIFIER_AUTHORITY RtlIdentifierAuthoritySid(PSID)
void RtlIdentifierAuthoritySid(Marshaler& m) { m.set_return(m.arg_ptr(0) + 2); }
// PULONG RtlSubAuthoritySid(PSID, ULONG SubAuthority)
void RtlSubAuthoritySid(Marshaler& m) {
    m.set_return(m.arg_ptr(0) + 8 + 4u * static_cast<u32>(m.arg(1)));
}
// PUCHAR RtlSubAuthorityCountSid(PSID)
void RtlSubAuthorityCountSid(Marshaler& m) { m.set_return(m.arg_ptr(0) + 1); }

// NTSTATUS RtlConvertSidToUnicodeString(PUNICODE_STRING, PSID,
//     BOOLEAN AllocateDestinationString)
void RtlConvertSidToUnicodeString(Marshaler& m, NtdllExtManager& mgr) {
    const GuestAddr us = m.arg_ptr(0);
    const GuestAddr sid = m.arg_ptr(1);
    const bool allocate = (m.arg(2) & 0xFFu) != 0;
    if (SecurityStubs::is_valid_sid(m, sid) == 0) {
        m.set_return(kStatusInvalidSid);
        return;
    }
    const u8 count = m.read_u8(sid + 1).value_or(0);
    u64 authority = 0;
    for (u32 i = 0; i < 6; ++i) authority = (authority << 8) | m.read_u8(sid + 2 + i).value_or(0);
    std::string text = "S-" + std::to_string(m.read_u8(sid).value_or(1)) + "-";
    if (authority >= (1ull << 32)) {
        char hex[20];
        std::snprintf(hex, sizeof hex, "0x%012llX", static_cast<unsigned long long>(authority));
        text += hex;
    } else {
        text += std::to_string(authority);
    }
    for (u32 i = 0; i < count; ++i) text += "-" + std::to_string(m.read_u32(sid + 8 + 4 * i).value_or(0));
    const u16 bytes = static_cast<u16>(text.size() * 2);
    const bool is64 = m.cpu_is_64bit();
    GuestAddr buffer = 0;
    u16 maximum = 0;
    if (allocate) {
        HeapManager* heaps = mgr.heap_manager();
        buffer = heaps == nullptr ? 0 : heaps->heap_alloc(heaps->get_process_heap(), 0, bytes + 2u);
        if (buffer == 0) {
            m.set_return(nt_status::STATUS_NO_MEMORY);
            return;
        }
        maximum = static_cast<u16>(bytes + 2);
    } else {
        maximum = m.read_u16(us + 2).value_or(0);
        buffer = is64 ? m.read_u64(us + 8).value_or(0) : m.read_u32(us + 4).value_or(0);
        if (maximum < bytes) {
            m.set_return(kStatusBufferOverflow);
            return;
        }
    }
    for (usize i = 0; i < text.size(); ++i) (void)m.write_u16(buffer + i * 2, static_cast<u8>(text[i]));
    if (maximum >= bytes + 2) (void)m.write_u16(buffer + bytes, 0);
    (void)m.write_u16(us, bytes);
    (void)m.write_u16(us + 2, maximum);
    (void)m.write_ptr(us + (is64 ? 8u : 4u), buffer);
    m.set_return(nt_status::STATUS_SUCCESS);
}

// NTSTATUS NtAllocateLocallyUniqueId(PLUID Luid): the LUIDs
// AllocateLocallyUniqueId hands out (common/locally_unique_id.hpp).
void NtAllocateLocallyUniqueId(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(0);
    const u64 value = allocate_locally_unique_id();
    if (out == 0 || m.write_u32(out, static_cast<u32>(value)).is_err() ||
        m.write_u32(out + 4, static_cast<u32>(value >> 32)).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(nt_status::STATUS_SUCCESS);
}

void RtlWakeAddressSingle(Marshaler& m) { impl_WakeByAddressSingle(m); }
void RtlWakeAddressAll(Marshaler& m) { impl_WakeByAddressAll(m); }

constexpr ExportRow<void> kRtlSecurityExports[] = {
    row<void, bridge<advapi32::call_initialize_security_descriptor>>("RtlCreateSecurityDescriptor", 0, 8),
    row<void, bridge<advapi32::call_initialize_acl>>("RtlCreateAcl", 0, 12),
    row<void, bridge<advapi32::call_add_access_allowed_ace>>("RtlAddAccessAllowedAce", 0, 16),
    row<void, bridge<advapi32::call_add_access_allowed_ace_ex>>("RtlAddAccessAllowedAceEx", 0, 20),
    row<void, bridge<advapi32::call_add_access_denied_ace>>("RtlAddAccessDeniedAce", 0, 16),
    row<void, bridge<advapi32::call_add_access_denied_ace_ex>>("RtlAddAccessDeniedAceEx", 0, 20),
    row<void, bridge<advapi32::call_set_security_descriptor_control>>("RtlSetControlSecurityDescriptor", 0, 12),
    row<void, bridge<advapi32::call_make_self_relative_sd>>("RtlAbsoluteToSelfRelativeSD", 0, 12),
    row<void, RtlGetDaclSecurityDescriptor>("RtlGetDaclSecurityDescriptor", 0, 16),
    row<void, RtlGetOwnerSecurityDescriptor>("RtlGetOwnerSecurityDescriptor", 0, 12),
    row<void, RtlGetGroupSecurityDescriptor>("RtlGetGroupSecurityDescriptor", 0, 12),
    row<void, RtlGetControlSecurityDescriptor>("RtlGetControlSecurityDescriptor", 0, 12),
    row<void, RtlSetDaclSecurityDescriptor>("RtlSetDaclSecurityDescriptor", 0, 16),
    row<void, RtlSetOwnerSecurityDescriptor>("RtlSetOwnerSecurityDescriptor", 0, 12),
    row<void, RtlSetGroupSecurityDescriptor>("RtlSetGroupSecurityDescriptor", 0, 12),
    row<void, RtlGetAce>("RtlGetAce", 0, 12),
    row<void, RtlFirstFreeAce>("RtlFirstFreeAce", 0, 8),
    row<void, RtlCopySid>("RtlCopySid", 0, 12),
    row<void, RtlEqualSid>("RtlEqualSid", 0, 8),
    row<void, RtlEqualPrefixSid>("RtlEqualPrefixSid", 0, 8),
    row<void, RtlLengthSid>("RtlLengthSid", 0, 4),
    row<void, RtlInitializeSid>("RtlInitializeSid", 0, 12),
    row<void, RtlIdentifierAuthoritySid>("RtlIdentifierAuthoritySid", 0, 4),
    row<void, RtlSubAuthoritySid>("RtlSubAuthoritySid", 0, 8),
    row<void, RtlSubAuthorityCountSid>("RtlSubAuthorityCountSid", 0, 4),
    row<void, impl_RtlWaitOnAddress>("RtlWaitOnAddress", 0, 16),
    row<void, RtlWakeAddressSingle>("RtlWakeAddressSingle", 0, 4),
    row<void, RtlWakeAddressAll>("RtlWakeAddressAll", 0, 4),
    row<void, NtAllocateLocallyUniqueId>("NtAllocateLocallyUniqueId", 0, 4),
};

constexpr ExportRow<NtdllExtManager> kRtlSidStringExports[] = {
    row<NtdllExtManager, RtlConvertSidToUnicodeString>("RtlConvertSidToUnicodeString", 0, 12),
};

}  // namespace

void append_rtl_security_exports(NtdllExtManager& mgr, DllExports& exports) {
    append_rows(exports, kRtlSecurityExports);
    append_rows(exports, kRtlSidStringExports, mgr);
}

}  // namespace vitreo::winapi::ntdll
