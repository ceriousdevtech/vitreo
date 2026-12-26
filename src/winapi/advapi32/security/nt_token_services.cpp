// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_token_services.cpp
/// @brief NT token system services over SecurityStubs' token model, and
///        advapi32!AdjustTokenGroups.
///
/// The advapi32 token APIs are thin wrappers over these services on Windows
/// (same argument order, NTSTATUS mapped to a Win32 error). Vitreo keeps the
/// token model in SecurityStubs; the services below share the advapi32
/// handlers where the argument contract is identical and translate the
/// result back into the NTSTATUS the service returns, leaving the thread's
/// last error as it was. Measured rules (tools/oracle_probe/nt_token_probe.c,
/// .expected / .x86.expected / .elevated*.expected):
///  - Open*Token: a NULL out pointer is STATUS_ACCESS_VIOLATION; on failure
///    x64 leaves *TokenHandle alone, x86 (WOW64) stores 0; OBJ_INHERIT in
///    HandleAttributes marks the handle inheritable, other bits are ignored;
///    no impersonation token is STATUS_NO_TOKEN.
///  - NtQueryInformationToken: an unknown class is STATUS_INVALID_INFO_CLASS
///    with *ReturnLength untouched (0, 9 on a primary token, 14, 35, 36, 38,
///    45, 46, >= 49; WOW64 also refuses 40 and stores 0xFFFFFFEC for 49);
///    TokenAuditPolicy needs SeSecurityPrivilege enabled
///    (STATUS_PRIVILEGE_NOT_HELD, length untouched); TokenLinkedToken and
///    TokenElevation need the exact length (STATUS_INFO_LENGTH_MISMATCH);
///    a short buffer is STATUS_BUFFER_TOO_SMALL with the size; a NULL
///    ReturnLength is STATUS_ACCESS_VIOLATION on x64 and accepted by WOW64;
///    a handle to another object type is STATUS_OBJECT_TYPE_MISMATCH.
///  - NtAdjustPrivilegesToken: an unassigned privilege is
///    STATUS_NOT_ALL_ASSIGNED (a success code).
///  - NtSetInformationToken: an unknown class is STATUS_INVALID_INFO_CLASS.
///  - NtDuplicateToken: no ObjectAttributes / no SecurityQualityOfService
///    gives a SecurityAnonymous impersonation token; a TokenType other than
///    primary / impersonation is STATUS_INVALID_PARAMETER.

#include "winapi/advapi32/security/nt_token_services.hpp"

#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/error/nt_status_to_dos.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

constexpr u32 kStatusUnsuccessful = 0xC0000001u;
constexpr u32 kStatusNotAllAssigned = 0x00000106u;
constexpr u32 kStatusInvalidOwner = 0xC000005Au;
constexpr u32 kStatusInvalidPrimaryGroup = 0xC000005Bu;
constexpr u32 kStatusNoImpersonationToken = 0xC000005Cu;
constexpr u32 kStatusNoSuchLogonSession = 0xC000005Fu;
constexpr u32 kStatusPrivilegeNotHeld = 0xC0000061u;
constexpr u32 kStatusInvalidSid = 0xC0000078u;
constexpr u32 kStatusInvalidAcl = 0xC0000077u;
constexpr u32 kStatusNoToken = 0xC000007Cu;
constexpr u32 kStatusBadImpersonationLevel = 0xC00000A5u;
constexpr u32 kStatusBadTokenType = 0xC00000A8u;
constexpr u32 kObjInherit = 0x00000002u;
constexpr Handle kEffectiveToken = static_cast<Handle>(-6);

/// STATUS_OBJECT_TYPE_MISMATCH for a live handle to another object (or a
/// process / thread pseudo handle), STATUS_INVALID_HANDLE otherwise.
u32 not_a_token_status(SecurityStubs& stubs, Handle handle) {
    if (handle == static_cast<Handle>(-1) || handle == static_cast<Handle>(-2) ||
        stubs.handle_table().get_type(handle) != HandleType::Invalid) {
        return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    }
    return nt_status::STATUS_INVALID_HANDLE;
}

/// The NTSTATUS behind a Win32 error the shared advapi32 token code sets.
/// `invalid_parameter` is what ERROR_INVALID_PARAMETER stood for at the
/// call site (an info class or a parameter).
u32 status_of(SecurityStubs& stubs, Handle handle, u32 error,
              u32 invalid_parameter) {
    switch (error) {
    case error_codes::ERROR_SUCCESS: return nt_status::STATUS_SUCCESS;
    case error_codes::ERROR_ACCESS_DENIED: return nt_status::STATUS_ACCESS_DENIED;
    case error_codes::ERROR_INVALID_HANDLE: return not_a_token_status(stubs, handle);
    case error_codes::ERROR_INVALID_PARAMETER: return invalid_parameter;
    case error_codes::ERROR_INSUFFICIENT_BUFFER: return nt_status::STATUS_BUFFER_TOO_SMALL;
    case 24u /*ERROR_BAD_LENGTH*/: return nt_status::STATUS_INFO_LENGTH_MISMATCH;
    case error_codes::ERROR_NOACCESS: return nt_status::STATUS_ACCESS_VIOLATION;
    case error_codes::ERROR_NOT_ENOUGH_MEMORY: return nt_status::STATUS_NO_MEMORY;
    case 1008u /*ERROR_NO_TOKEN*/: return kStatusNoToken;
    case 1300u /*ERROR_NOT_ALL_ASSIGNED*/: return kStatusNotAllAssigned;
    case 1307u /*ERROR_INVALID_OWNER*/: return kStatusInvalidOwner;
    case 1308u /*ERROR_INVALID_PRIMARY_GROUP*/: return kStatusInvalidPrimaryGroup;
    case 1309u /*ERROR_NO_IMPERSONATION_TOKEN*/: return kStatusNoImpersonationToken;
    case 1312u /*ERROR_NO_SUCH_LOGON_SESSION*/: return kStatusNoSuchLogonSession;
    case 1314u /*ERROR_PRIVILEGE_NOT_HELD*/: return kStatusPrivilegeNotHeld;
    case 1336u /*ERROR_INVALID_ACL*/: return kStatusInvalidAcl;
    case 1337u /*ERROR_INVALID_SID*/: return kStatusInvalidSid;
    case 1346u /*ERROR_BAD_IMPERSONATION_LEVEL*/: return kStatusBadImpersonationLevel;
    case 1349u /*ERROR_BAD_TOKEN_TYPE*/: return kStatusBadTokenType;
    default: return kStatusUnsuccessful;
    }
}

/// Run a shared advapi32 handler, return its outcome as an NTSTATUS and
/// leave the caller's last error untouched (services do not set it).
template <typename Fn>
u32 run_shared(Marshaler& m, SecurityStubs& stubs, Handle handle,
               u32 invalid_parameter, Fn&& fn) {
    const u32 saved = get_last_error();
    set_last_error(error_codes::ERROR_SUCCESS);
    fn(m, stubs);
    const bool ok = m.return_value() != 0;
    const u32 error = get_last_error();
    set_last_error(saved);
    if (ok) {
        return error == 1300u ? kStatusNotAllAssigned : nt_status::STATUS_SUCCESS;
    }
    const u32 status = status_of(stubs, handle, error, invalid_parameter);
    return status == nt_status::STATUS_SUCCESS ? kStatusUnsuccessful
                                               : status;
}

void store_failed_handle(Marshaler& m, GuestAddr out) {
    if (!m.cpu_is_64bit()) (void)m.write_ptr(out, 0);
}

void mark_inherit(SecurityStubs& stubs, Handle handle, u32 attributes) {
    if ((attributes & kObjInherit) != 0) {
        (void)stubs.handle_table().set_flags(handle, HandleFlags::Inherit,
                                             HandleFlags::Inherit);
    }
}

/// The classes NtQueryInformationToken knows (TOKEN_INFORMATION_CLASS as
/// measured: 1..48 less 14, 35, 36, 38, 45, 46; 40 not through WOW64).
bool known_query_class(u32 info_class, bool is64) {
    if (info_class == 0 || info_class >= 49) return false;
    switch (info_class) {
    case 14: case 35: case 36: case 38: case 45: case 46: return false;
    case 40: return is64;
    default: return true;
    }
}

/// One SID read from guest memory (revision 1, at most 15 sub-authorities).
bool read_sid(Marshaler& m, GuestAddr address, std::vector<u8>& sid) {
    if (address == 0) return false;
    const auto header = m.read_u8(address);
    const auto count = m.read_u8(address + 1);
    if (header.is_err() || count.is_err() || header.value() != 1 ||
        count.value() > 15) {
        return false;
    }
    sid.resize(8u + 4u * count.value());
    for (usize i = 0; i < sid.size(); ++i) {
        const auto byte = m.read_u8(address + i);
        if (byte.is_err()) return false;
        sid[i] = byte.value();
    }
    return true;
}

}  // namespace

// NTSTATUS NtOpenProcessToken(HANDLE ProcessHandle, ACCESS_MASK DesiredAccess,
//                             PHANDLE TokenHandle)
// NTSTATUS NtOpenProcessTokenEx(HANDLE ProcessHandle, ACCESS_MASK
//                               DesiredAccess, ULONG HandleAttributes,
//                               PHANDLE TokenHandle)
void nt_open_process_token(Marshaler& m, SecurityStubs& stubs, bool ex) {
    const Handle process = static_cast<Handle>(m.arg(0));
    const u32 access = static_cast<u32>(m.arg(1));
    const u32 attributes = ex ? static_cast<u32>(m.arg(2)) : 0u;
    const GuestAddr out = m.arg_ptr(ex ? 3 : 2);
    if (out == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    Handle token = NULL_HANDLE;
    u32 error = error_codes::ERROR_SUCCESS;
    // 0xFFFFFFFF asks for rights no token has (see OpenProcessToken).
    const bool ok = access != HandleAccess::All &&
                    stubs.open_process_token(process, access, token, error);
    if (!ok) {
        if (access == HandleAccess::All) error = error_codes::ERROR_ACCESS_DENIED;
        store_failed_handle(m, out);
        m.set_return(status_of(stubs, process, error,
                               nt_status::STATUS_INVALID_PARAMETER));
        return;
    }
    mark_inherit(stubs, token, attributes);
    if (m.write_ptr(out, token).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(nt_status::STATUS_SUCCESS);
}

// NTSTATUS NtOpenThreadToken(HANDLE ThreadHandle, ACCESS_MASK DesiredAccess,
//                            BOOLEAN OpenAsSelf, PHANDLE TokenHandle)
// NTSTATUS NtOpenThreadTokenEx(HANDLE ThreadHandle, ACCESS_MASK DesiredAccess,
//                              BOOLEAN OpenAsSelf, ULONG HandleAttributes,
//                              PHANDLE TokenHandle)
void nt_open_thread_token(Marshaler& m, SecurityStubs& stubs, bool ex) {
    const Handle thread = static_cast<Handle>(m.arg(0));
    const u32 access = static_cast<u32>(m.arg(1));
    // OpenAsSelf selects the identity the access check runs under; the
    // capsule's single user makes both identities the same.
    const u32 attributes = ex ? static_cast<u32>(m.arg(3)) : 0u;
    const GuestAddr out = m.arg_ptr(ex ? 4 : 3);
    if (out == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    Handle token = NULL_HANDLE;
    u32 error = error_codes::ERROR_SUCCESS;
    if (!stubs.open_thread_token(thread, access, token, error)) {
        store_failed_handle(m, out);
        m.set_return(status_of(stubs, thread, error,
                               nt_status::STATUS_INVALID_PARAMETER));
        return;
    }
    mark_inherit(stubs, token, attributes);
    if (m.write_ptr(out, token).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(nt_status::STATUS_SUCCESS);
}

// NTSTATUS NtQueryInformationToken(HANDLE TokenHandle,
//     TOKEN_INFORMATION_CLASS TokenInformationClass, PVOID TokenInformation,
//     ULONG TokenInformationLength, PULONG ReturnLength)
void nt_query_information_token(Marshaler& m, SecurityStubs& stubs) {
    const Handle token = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr return_length = m.arg_ptr(4);
    const bool is64 = m.cpu_is_64bit();
    if (!stubs.is_token_handle(token)) {
        m.set_return(not_a_token_status(stubs, token));
        return;
    }
    if (!known_query_class(info_class, is64) ||
        (info_class == 9 && stubs.token_type(token) != 2)) {
        // WOW64's thunk reports a length for the first class past the
        // table (nt_token_probe.x86.expected class 49).
        if (!is64 && info_class == 49 && return_length != 0) {
            (void)m.write_u32(return_length, 0xFFFFFFECu);
        }
        m.set_return(nt_status::STATUS_INVALID_INFO_CLASS);
        return;
    }
    if (info_class == 16 && !stubs.privilege_enabled(kEffectiveToken, 8)) {
        m.set_return(kStatusPrivilegeNotHeld);  // SeSecurityPrivilege
        return;
    }
    if (is64 && return_length == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(run_shared(m, stubs, token, nt_status::STATUS_INVALID_INFO_CLASS,
                            call_get_token_information));
}

// NTSTATUS NtAdjustPrivilegesToken(HANDLE TokenHandle,
//     BOOLEAN DisableAllPrivileges, PTOKEN_PRIVILEGES NewState,
//     ULONG BufferLength, PTOKEN_PRIVILEGES PreviousState,
//     PULONG ReturnLength)
void nt_adjust_privileges_token(Marshaler& m, SecurityStubs& stubs) {
    const Handle token = static_cast<Handle>(m.arg(0));
    if (!stubs.is_token_handle(token)) {
        m.set_return(not_a_token_status(stubs, token));
        return;
    }
    m.set_return(run_shared(m, stubs, token, nt_status::STATUS_INVALID_PARAMETER,
                            call_adjust_token_privileges));
}

namespace {

/// NtAdjustGroupsToken's body as an NTSTATUS (shared with AdjustTokenGroups).
u32 adjust_groups(Marshaler& m, SecurityStubs& stubs) {
    constexpr u32 TOKEN_QUERY = 0x0008, TOKEN_ADJUST_GROUPS = 0x0040;
    const Handle token = static_cast<Handle>(m.arg(0));
    const bool reset = (m.arg(1) & 0xFFu) != 0;
    const GuestAddr new_state = m.arg_ptr(2);
    const u32 buffer_length = static_cast<u32>(m.arg(3));
    const GuestAddr previous_state = m.arg_ptr(4);
    const GuestAddr return_length = m.arg_ptr(5);
    const bool is64 = m.cpu_is_64bit();
    if (!stubs.is_token_handle(token)) return not_a_token_status(stubs, token);
    if (!stubs.is_real_token_handle(token) ||
        !stubs.token_has_access(
            token, TOKEN_ADJUST_GROUPS | (previous_state != 0 ? TOKEN_QUERY : 0u))) {
        return nt_status::STATUS_ACCESS_DENIED;
    }
    std::vector<std::pair<std::vector<u8>, u32>> requested;
    if (!reset) {
        if (new_state == 0) return nt_status::STATUS_INVALID_PARAMETER;
        const auto count = m.read_u32(new_state);
        if (count.is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
        if (count.value() > 4096) return nt_status::STATUS_INVALID_PARAMETER;
        const u32 ptr = is64 ? 8u : 4u;
        const u32 entry = 2u * ptr;
        for (u32 i = 0; i < count.value(); ++i) {
            const GuestAddr slot = new_state + ptr + i * entry;
            const GuestAddr sid_address =
                is64 ? m.read_u64(slot).value_or(0) : m.read_u32(slot).value_or(0);
            const auto attributes = m.read_u32(slot + ptr);
            if (attributes.is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
            std::vector<u8> sid;
            if (!read_sid(m, sid_address, sid)) return kStatusInvalidSid;
            requested.emplace_back(std::move(sid), attributes.value());
        }
    }
    const u32 status = stubs.adjust_token_groups_status(token, reset, requested);
    if (status != nt_status::STATUS_SUCCESS && status != kStatusNotAllAssigned) {
        return status;
    }
    // Nothing a Vitreo token holds can change state (see
    // adjust_token_groups_status), so PreviousState lists no group.
    const u32 needed = is64 ? 8u : 4u;
    if (return_length != 0 && m.write_u32(return_length, needed).is_err()) {
        return nt_status::STATUS_ACCESS_VIOLATION;
    }
    if (previous_state != 0) {
        if (buffer_length < needed) return nt_status::STATUS_BUFFER_TOO_SMALL;
        if (m.write_u32(previous_state, 0).is_err()) {
            return nt_status::STATUS_ACCESS_VIOLATION;
        }
    }
    return status;
}

// BOOL AdjustTokenGroups(HANDLE TokenHandle, BOOL ResetToDefault,
//     PTOKEN_GROUPS NewState, DWORD BufferLength, PTOKEN_GROUPS PreviousState,
//     PDWORD ReturnLength)
void advapi32_AdjustTokenGroups(Marshaler& m, SecurityStubs& stubs) {
    const u32 status = adjust_groups(m, stubs);
    if (status == nt_status::STATUS_SUCCESS || status == kStatusNotAllAssigned) {
        // Like AdjustTokenPrivileges: TRUE, and the last error says whether
        // every group was assigned.
        set_last_error(status == kStatusNotAllAssigned
                           ? 1300u /*ERROR_NOT_ALL_ASSIGNED*/
                           : error_codes::ERROR_SUCCESS);
        m.set_return(1);
        return;
    }
    set_last_error(rtl_nt_status_to_dos_error(status));
    m.set_return(0);
}

constexpr ExportRow<SecurityStubs> kAdjustTokenGroupsExports[] = {
    row<SecurityStubs, advapi32_AdjustTokenGroups>("AdjustTokenGroups", 0, 24),
};

}  // namespace

// NTSTATUS NtAdjustGroupsToken(HANDLE TokenHandle, BOOLEAN ResetToDefault,
//     PTOKEN_GROUPS NewState, ULONG BufferLength,
//     PTOKEN_GROUPS PreviousState, PULONG ReturnLength)
void nt_adjust_groups_token(Marshaler& m, SecurityStubs& stubs) {
    m.set_return(adjust_groups(m, stubs));
}

// NTSTATUS NtSetInformationToken(HANDLE TokenHandle,
//     TOKEN_INFORMATION_CLASS TokenInformationClass, PVOID TokenInformation,
//     ULONG TokenInformationLength)
void nt_set_information_token(Marshaler& m, SecurityStubs& stubs) {
    const Handle token = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    if (!stubs.is_token_handle(token)) {
        m.set_return(not_a_token_status(stubs, token));
        return;
    }
    if (info_class == 0 || info_class > 52) {
        m.set_return(nt_status::STATUS_INVALID_INFO_CLASS);
        return;
    }
    m.set_return(run_shared(m, stubs, token, nt_status::STATUS_INVALID_PARAMETER,
                            call_set_token_information));
}

// NTSTATUS NtDuplicateToken(HANDLE ExistingTokenHandle,
//     ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
//     BOOLEAN EffectiveOnly, TOKEN_TYPE TokenType, PHANDLE NewTokenHandle)
void nt_duplicate_token(Marshaler& m, SecurityStubs& stubs) {
    const Handle existing = static_cast<Handle>(m.arg(0));
    const u32 access = static_cast<u32>(m.arg(1));
    const GuestAddr attributes_address = m.arg_ptr(2);
    const bool effective_only = (m.arg(3) & 0xFFu) != 0;
    const u32 token_type = static_cast<u32>(m.arg(4));
    const GuestAddr out = m.arg_ptr(5);
    const bool is64 = m.cpu_is_64bit();
    if (out == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    // OBJECT_ATTRIBUTES: Attributes at 0x18 / 0x0C, SecurityQualityOfService
    // at 0x28 / 0x14; SECURITY_QUALITY_OF_SERVICE.ImpersonationLevel at +4.
    u32 level = 0;  // SecurityAnonymous without a QoS (dup_imp_nooa)
    u32 object_attributes = 0;
    if (attributes_address != 0) {
        const auto attrs = m.read_u32(attributes_address + (is64 ? 0x18u : 0x0Cu));
        const GuestAddr qos = is64
            ? m.read_u64(attributes_address + 0x28).value_or(0)
            : m.read_u32(attributes_address + 0x14).value_or(0);
        if (attrs.is_err()) {
            m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
            return;
        }
        object_attributes = attrs.value();
        if (qos != 0) {
            const auto qos_level = m.read_u32(qos + 4);
            if (qos_level.is_err()) {
                m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
                return;
            }
            level = qos_level.value();
        }
    }
    if (token_type != 1 && token_type != 2) {
        m.set_return(nt_status::STATUS_INVALID_PARAMETER);
        return;
    }
    Handle token = NULL_HANDLE;
    const u32 error = stubs.duplicate_token_ex(
        existing, access, token_type == 2 ? level : 2u, token_type, token,
        effective_only);
    if (error != error_codes::ERROR_SUCCESS) {
        m.set_return(status_of(stubs, existing, error,
                               nt_status::STATUS_INVALID_PARAMETER));
        return;
    }
    mark_inherit(stubs, token, object_attributes);
    if (m.write_ptr(out, token).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    m.set_return(nt_status::STATUS_SUCCESS);
}

void add_adjust_token_groups_export(DllExports& exports, SecurityStubs& stubs) {
    append_rows(exports, kAdjustTokenGroupsExports, stubs);
}

} // namespace vitreo::winapi::advapi32
