// SPDX-License-Identifier: LGPL-2.1-only
/// @file authz_access.cpp
/// @brief AuthzInitializeResourceManager, AuthzInitializeContextFrom{Token,Sid},
/// AuthzAccessCheck / AuthzCachedAccessCheck and the matching frees.
///
/// Contract: the Microsoft Learn pages of each function (authz.h) and
/// "How DACLs Control Access to an Object"; every undocumented rule below was
/// measured on Windows 11 by tools/oracle_probe/wine_staples_security_probe.c
/// (tests/oracle_data/wine_staples_security_probe{32,64}.expected, authz_* and
/// ac*_ rows; x86 = x64). Contexts are built from Vitreo's token model
/// (advapi32 SecurityStubs::token_identity), descriptors are read with the
/// advapi32 SDDL capture, so the SIDs, groups and privileges an Authz check
/// sees are the ones AccessCheck and GetTokenInformation report.

#include "authz.hpp"

#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace vitreo::winapi::inline authz {

namespace {

constexpr u32 AUTHZ_RM_FLAG_NO_AUDIT = 0x1;
constexpr u32 AUTHZ_RM_FLAG_INITIALIZE_UNDER_IMPERSONATION = 0x2;
constexpr u32 AUTHZ_RM_FLAG_NO_CENTRAL_ACCESS_POLICIES = 0x4;
constexpr u32 AUTHZ_VALID_RM_INIT_FLAGS = AUTHZ_RM_FLAG_NO_AUDIT |
    AUTHZ_RM_FLAG_INITIALIZE_UNDER_IMPERSONATION | AUTHZ_RM_FLAG_NO_CENTRAL_ACCESS_POLICIES;
constexpr u32 AUTHZ_SKIP_TOKEN_GROUPS = 0x2;
constexpr u32 AUTHZ_REQUIRE_S4U_LOGON = 0x4;

constexpr u32 ERROR_PRIVILEGE_NOT_HELD = 1314;
constexpr u32 ERROR_NO_TOKEN = 1008;
constexpr u32 ERROR_INVALID_SID = 1337;
constexpr u32 ERROR_NONE_MAPPED = 1332;
constexpr u32 ERROR_GENERIC_NOT_MAPPED = 1360;
constexpr u32 ERROR_ACCESS_DENIED = 5;

constexpr u32 TOKEN_QUERY = 0x0008;
constexpr u32 kMaximumAllowed = 0x02000000u;
constexpr u32 kAccessSystemSecurity = 0x01000000u;
constexpr u32 kGenericBits = 0xF0000000u;
constexpr u32 kReadControl = 0x00020000u;
constexpr u32 kWriteDac = 0x00040000u;
constexpr u32 kWriteOwner = 0x00080000u;
/// STANDARD_RIGHTS_ALL | SPECIFIC_RIGHTS_ALL: what a NULL DACL grants to a
/// MAXIMUM_ALLOWED check that has no generic mapping (measured 0x1fffff).
constexpr u32 kAllRights = 0x001FFFFFu;
constexpr u32 kSeGroupEnabled = 0x4u;
constexpr u32 kSeGroupUseForDenyOnly = 0x10u;
constexpr u32 kSePrivilegeEnabled = 0x2u;
constexpr u64 kSeSecurityPrivilege = 8;
constexpr u64 kSeTakeOwnershipPrivilege = 9;
constexpr u64 kSeAuditPrivilege = 21;
constexpr u16 kAccessMaxLevel = 4;

constexpr Handle kProcessTokenPseudo = 0xFFFFFFFCu;
constexpr Handle kThreadTokenPseudo = 0xFFFFFFFBu;
constexpr Handle kEffectiveTokenPseudo = 0xFFFFFFFAu;

[[nodiscard]] std::vector<u8> sid_of(const char* text) {
    std::vector<u8> sid;
    (void)sddl::string_to_sid(text, sid);
    return sid;
}

[[nodiscard]] std::vector<u8> sid_at(std::span<const u8> bytes, usize at) {
    if (at + 8 > bytes.size()) return {};
    const usize len = 8u + bytes[at + 1] * 4u;
    if (at + len > bytes.size()) return {};
    return {bytes.begin() + static_cast<std::ptrdiff_t>(at),
            bytes.begin() + static_cast<std::ptrdiff_t>(at + len)};
}

/// A SID in guest memory, as IsValidSid accepts it (revision 1, at most 15
/// sub-authorities); nullopt when it is not one.
[[nodiscard]] std::optional<std::vector<u8>> read_sid(Marshaler& m, GuestAddr at) {
    if (at == 0) return std::nullopt;
    const auto revision = m.read_u8(at);
    const auto count = m.read_u8(at + 1);
    if (revision.is_err() || count.is_err() || revision.value() != 1 || count.value() > 15) {
        return std::nullopt;
    }
    std::vector<u8> sid(8u + count.value() * 4u);
    if (m.memory().read_bytes(at, sid.data(), sid.size()).is_err()) return std::nullopt;
    return sid;
}

[[nodiscard]] bool has_enabled_privilege(const SecurityStubs::TokenIdentity& id, u64 luid) {
    return std::any_of(id.privileges.begin(), id.privileges.end(), [luid](const auto& p) {
        return p.luid == luid && (p.attributes & kSePrivilegeEnabled) != 0;
    });
}

[[nodiscard]] AuthzManager::Principal principal_from(const SecurityStubs::TokenIdentity& id) {
    AuthzManager::Principal p;
    p.user = id.user;
    p.user_deny_only = id.user_deny_only;
    for (const auto& g : id.groups) p.groups.push_back({g.sid, g.attributes});
    p.restricting = id.restricting;
    for (const auto& priv : id.privileges) {
        if ((priv.attributes & kSePrivilegeEnabled) != 0) p.enabled_privileges.push_back(priv.luid);
    }
    return p;
}

/// One effective DACL entry.
struct Ace {
    bool deny{false};
    bool callback{false};
    u32 mask{0};
    std::vector<u8> sid;
    std::optional<std::array<u8, 16>> object_type;
};

/// The ACEs of one ACL that take part in a DACL walk; inherit-only ACEs are
/// skipped and ACE types other than the allow / deny families (audit, alarm,
/// label, resource attribute, scoped policy, trust) are not DACL entries.
void collect_aces(const std::vector<u8>& acl, std::vector<Ace>& out) {
    if (acl.size() < 8) return;
    const u32 count = static_cast<u32>(acl[4] | (acl[5] << 8));
    usize off = 8;
    for (u32 i = 0; i < count && off + 8 <= acl.size(); ++i) {
        const u8 type = acl[off];
        const u8 flags = acl[off + 1];
        const usize size = static_cast<usize>(acl[off + 2] | (acl[off + 3] << 8));
        if (size < 8 || off + size > acl.size()) break;
        const std::span<const u8> ace(acl.data() + off, size);
        off += size;
        if ((flags & 0x08u) != 0) continue;  // INHERIT_ONLY_ACE
        Ace entry;
        std::memcpy(&entry.mask, ace.data() + 4, 4);
        // Generic, MAXIMUM_ALLOWED and ACCESS_SYSTEM_SECURITY bits in an ACE
        // grant nothing: with no generic mapping they are never mapped
        // (measured: ack_*, an allow-GA ACE grants no right at all).
        entry.mask &= ~(kGenericBits | kMaximumAllowed | kAccessSystemSecurity);
        switch (type) {
        case 0x00: case 0x01: case 0x09: case 0x0A:
            entry.deny = type == 0x01 || type == 0x0A;
            entry.callback = type >= 0x09;
            entry.sid = sid_at(ace, 8);
            break;
        case 0x05: case 0x06: case 0x0B: case 0x0C: {
            if (size < 12) continue;
            entry.deny = type == 0x06 || type == 0x0C;
            entry.callback = type >= 0x0B;
            u32 object_flags = 0;
            std::memcpy(&object_flags, ace.data() + 8, 4);
            usize at = 12;
            if ((object_flags & 1u) != 0) {
                if (size < at + 16) continue;
                std::array<u8, 16> guid{};
                std::memcpy(guid.data(), ace.data() + at, 16);
                entry.object_type = guid;
                at += 16;
            }
            if ((object_flags & 2u) != 0) at += 16;  // InheritedObjectType
            entry.sid = sid_at(ace, at);
            break;
        }
        default:
            continue;
        }
        out.push_back(std::move(entry));
    }
}

[[nodiscard]] bool is_owner_rights(const std::vector<u8>& sid) {
    static const std::vector<u8> kOwnerRights = sid_of("S-1-3-4");
    return sid == kOwnerRights;
}

/// The nodes an ACE reaches: every node for a plain ACE, else the node of
/// its object type and that node's subtree (empty when the type is not in
/// the list).
[[nodiscard]] std::vector<usize> reached(const Ace& ace,
                                         const std::vector<AuthzManager::ObjectType>& types,
                                         usize nodes) {
    std::vector<usize> out;
    if (!ace.object_type || types.empty()) {
        // An object ACE with a type applies to the object itself only when
        // the caller asked about types (AccessCheck rule, advapi32).
        if (ace.object_type) return out;
        for (usize i = 0; i < nodes; ++i) out.push_back(i);
        return out;
    }
    for (usize i = 0; i < types.size(); ++i) {
        if (types[i].guid != *ace.object_type) continue;
        out.push_back(i);
        for (usize j = i + 1; j < types.size() && types[j].level > types[i].level; ++j) out.push_back(j);
        break;
    }
    return out;
}

/// One DACL walk over a principal set: granted / denied bits per node.
void walk(const std::vector<Ace>& aces, const std::vector<std::vector<u8>>& principals,
          const std::vector<std::vector<u8>>& deny_only, const std::vector<u8>& owner,
          const std::vector<u8>& principal_self,
          const std::vector<AuthzManager::ObjectType>& types, std::vector<u32>& granted) {
    static const std::vector<u8> kPrincipalSelf = sid_of("S-1-5-10");
    const usize nodes = granted.size();
    auto has = [](const std::vector<std::vector<u8>>& set, const std::vector<u8>& sid) {
        return std::find(set.begin(), set.end(), sid) != set.end();
    };
    const bool is_owner = !owner.empty() && has(principals, owner);
    const bool owner_rights_ace = std::any_of(aces.begin(), aces.end(),
                                              [](const Ace& a) { return is_owner_rights(a.sid); });
    // The owner holds READ_CONTROL | WRITE_DAC unless an OWNER RIGHTS ACE
    // restates its rights (measured: acf / aci / acj rows).
    const u32 implicit = (is_owner && !owner_rights_ace) ? (kReadControl | kWriteDac) : 0u;
    std::vector<u32> denied(nodes, 0);
    for (auto& g : granted) g = implicit;
    for (const auto& ace : aces) {
        const std::vector<u8>& sid =
            (!principal_self.empty() && ace.sid == kPrincipalSelf) ? principal_self : ace.sid;
        const bool matches = is_owner_rights(sid) ? is_owner
                                                  : (has(principals, sid) || (ace.deny && has(deny_only, sid)));
        if (!matches) continue;
        for (const usize n : reached(ace, types, nodes)) {
            if (ace.deny) denied[n] |= ace.mask & ~granted[n];
            else granted[n] |= ace.mask & ~denied[n];
        }
    }
    // A right every child of a node holds is the node's too (measured:
    // ac_obj_max root 0x11 with one child, ac_obj_siblings root 0x1).
    for (usize i = types.size(); i-- > 0;) {
        u32 all = 0xFFFFFFFFu;
        bool any = false;
        for (usize j = i + 1; j < types.size() && types[j].level > types[i].level; ++j) {
            if (types[j].level != types[i].level + 1) continue;
            all &= granted[j];
            any = true;
        }
        if (any) granted[i] |= all;
    }
}

} // namespace

u32 AuthzManager::evaluate(const Principal& principal, u32 desired,
                           const std::vector<u8>& principal_self,
                           const std::vector<ObjectType>& types,
                           const std::vector<Descriptor>& descriptors,
                           std::vector<u32>& granted, std::vector<u32>& errors) {
    const usize nodes = types.empty() ? 1 : types.size();
    granted.assign(nodes, 0);
    errors.assign(nodes, ERROR_ACCESS_DENIED);
    if (descriptors.empty() || descriptors.front().owner.empty()) {
        return error_codes::ERROR_INVALID_PARAMETER;  // Learn: OWNER and DACL required
    }
    if ((desired & kGenericBits) != 0) return ERROR_GENERIC_NOT_MAPPED;

    // DACL of the whole object: the primary descriptor's (NULL = every
    // right), then each optional descriptor's, NULL ones as empty.
    const Descriptor& primary = descriptors.front();
    const bool null_dacl = !primary.dacl_present || primary.dacl_null;
    std::vector<Ace> aces;
    if (!null_dacl) {
        for (const auto& d : descriptors) {
            if (d.dacl_present && !d.dacl_null) collect_aces(d.dacl, aces);
        }
    }
    if (std::any_of(aces.begin(), aces.end(), [](const Ace& a) { return a.callback; })) {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED authz!AuthzAccessCheck: callback and "
                                 "conditional ACEs\n");
        });
        return error_codes::ERROR_CALL_NOT_IMPLEMENTED;
    }

    const bool maximum = (desired & kMaximumAllowed) != 0;
    u32 request = desired & ~(kMaximumAllowed | kAccessSystemSecurity);
    auto privileged_luid = [&](u64 luid) {
        return std::find(principal.enabled_privileges.begin(), principal.enabled_privileges.end(),
                         luid) != principal.enabled_privileges.end();
    };
    u32 privileged = 0;
    if ((desired & kAccessSystemSecurity) != 0) {
        // Only an enabled SeSecurityPrivilege grants it (measured: ac*_h).
        if (!privileged_luid(kSeSecurityPrivilege)) {
            errors.assign(nodes, ERROR_PRIVILEGE_NOT_HELD);
            return 0;
        }
        privileged |= kAccessSystemSecurity;
    }
    if ((request & kWriteOwner) != 0 && privileged_luid(kSeTakeOwnershipPrivilege)) {
        privileged |= kWriteOwner;
        request &= ~kWriteOwner;
    }

    std::vector<std::vector<u8>> principals, deny_only;
    if (!principal.user.empty()) (principal.user_deny_only ? deny_only : principals).push_back(principal.user);
    for (const auto& g : principal.groups) {
        if ((g.attributes & kSeGroupUseForDenyOnly) != 0) deny_only.push_back(g.sid);
        else if ((g.attributes & kSeGroupEnabled) != 0) principals.push_back(g.sid);
    }
    std::vector<u32> allowed(nodes, 0);
    if (null_dacl) {
        allowed.assign(nodes, kAllRights | request);
    } else {
        walk(aces, principals, deny_only, primary.owner, principal_self, types, allowed);
        if (!principal.restricting.empty()) {
            std::vector<u32> restricted(nodes, 0);
            walk(aces, principal.restricting, {}, primary.owner, principal_self, types, restricted);
            for (usize i = 0; i < nodes; ++i) allowed[i] &= restricted[i];
        }
    }
    // Mandatory integrity labels are not applied by AuthzAccessCheck
    // (measured: acp / acq / acr, a High label with NO_WRITE_UP and friends
    // changes nothing for any context).
    for (usize i = 0; i < nodes; ++i) {
        u32 result = 0;
        if (maximum) {
            if ((request & ~allowed[i]) == 0) result = allowed[i] | privileged;
        } else if ((request & ~allowed[i]) == 0) {
            result = request | privileged;
        }
        granted[i] = result;
        errors[i] = result != 0 ? 0u : ERROR_ACCESS_DENIED;
    }
    return 0;
}

// BOOL AuthzInitializeResourceManager(DWORD Flags,
//     PFN_AUTHZ_DYNAMIC_ACCESS_CHECK, PFN_AUTHZ_COMPUTE_DYNAMIC_GROUPS,
//     PFN_AUTHZ_FREE_DYNAMIC_GROUPS, PCWSTR szResourceManagerName,
//     PAUTHZ_RESOURCE_MANAGER_HANDLE) -- stdcall 24.
// Measured: a flag outside AUTHZ_VALID_RM_INIT_FLAGS or a NULL handle
// pointer is ERROR_INVALID_PARAMETER; without AUTHZ_RM_FLAG_NO_AUDIT the
// caller needs SeAuditPrivilege enabled (ERROR_PRIVILEGE_NOT_HELD, checked
// first), and AUTHZ_RM_FLAG_INITIALIZE_UNDER_IMPERSONATION needs a thread
// token (ERROR_NO_TOKEN). The handle is NULLed on failure; success sets the
// last error to 0. The name is optional.
void AuthzManager::initialize_resource_manager(Marshaler& m) {
    const u32 flags = m.arg32(0);
    const u64 dynamic_check = m.arg(1);
    const u64 compute_groups = m.arg(2);
    const u64 free_groups = m.arg(3);
    (void)m.arg_ptr(4);  // szResourceManagerName: only names the manager
    const GuestAddr out = m.arg_ptr(5);
    auto fail = [&](u32 error) {
        if (out != 0) (void)m.write_ptr(out, 0);
        set_last_error(error);
        m.set_return(0);
    };
    if (out == 0 || (flags & ~AUTHZ_VALID_RM_INIT_FLAGS) != 0) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    bool impersonating = false;
    SecurityStubs::TokenIdentity id;
    if (m_security != nullptr) id = m_security->effective_identity(impersonating);
    if ((flags & AUTHZ_RM_FLAG_NO_AUDIT) == 0 && !has_enabled_privilege(id, kSeAuditPrivilege)) {
        return fail(ERROR_PRIVILEGE_NOT_HELD);
    }
    if ((flags & AUTHZ_RM_FLAG_INITIALIZE_UNDER_IMPERSONATION) != 0 && !impersonating) {
        return fail(ERROR_NO_TOKEN);
    }
    u64 handle = 0;
    {
        std::lock_guard lock(m_mutex);
        handle = new_handle();
        m_resource_managers[handle] = {flags, dynamic_check, compute_groups, free_groups};
    }
    (void)m.write_ptr(out, handle);
    set_last_error(0);
    m.set_return(1);
}

// BOOL AuthzFreeResourceManager(AUTHZ_RESOURCE_MANAGER_HANDLE) -- stdcall 4.
// Measured: NULL is ERROR_INVALID_PARAMETER; success leaves the last error.
void AuthzManager::free_resource_manager(Marshaler& m) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(m_mutex);
    if (handle == 0 || m_resource_managers.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

namespace {

/// LUID Identifier is passed by value: two stack slots on x86, one register
/// / slot on x64, so the arguments after it sit one slot further on x86.
[[nodiscard]] usize after_luid(const Marshaler& m, usize x64_index) {
    return m.cpu_is_64bit() ? x64_index : x64_index + 1;
}

void report_dynamic_groups_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED authz!AuthzInitializeContext: "
                             "AuthzComputeGroupsCallback of the resource manager\n");
    });
}

} // namespace

// BOOL AuthzInitializeContextFromToken(DWORD Flags, HANDLE TokenHandle,
//     AUTHZ_RESOURCE_MANAGER_HANDLE, PLARGE_INTEGER pExpirationTime,
//     LUID Identifier, PVOID DynamicGroupArgs, PAUTHZ_CLIENT_CONTEXT_HANDLE)
// -- stdcall 32. Flags are reserved (measured: 1 and 8 accepted). Measured:
// a NULL resource manager, token or handle pointer is
// ERROR_INVALID_PARAMETER with the handle untouched; after that the handle
// is NULLed and a handle that is not a token is ERROR_INVALID_HANDLE, a
// token without TOKEN_QUERY ERROR_ACCESS_DENIED; GetCurrentProcessToken()
// (-4) is accepted. Success leaves the last error. The context holds the
// token's user, groups, restricting SIDs and enabled privileges as they are
// now (expiration is not enforced, Learn).
void AuthzManager::initialize_context_from_token(Marshaler& m) {
    (void)m.arg32(0);
    const Handle token = static_cast<Handle>(m.arg(1));
    const u64 rm = m.arg(2);
    (void)m.arg_ptr(3);  // pExpirationTime: not enforced
    (void)m.arg_ptr(after_luid(m, 5));  // DynamicGroupArgs
    const GuestAddr out = m.arg_ptr(after_luid(m, 6));
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (rm == 0 || token == 0 || out == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    (void)m.write_ptr(out, 0);
    if (m_security == nullptr) return fail(error_codes::ERROR_INVALID_HANDLE);
    ResourceManager manager;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_resource_managers.find(rm);
        if (it == m_resource_managers.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        manager = it->second;
    }
    SecurityStubs::TokenIdentity id;
    if (token == kProcessTokenPseudo) {
        id = m_security->token_identity(kProcessTokenPseudo);
    } else if (token == kThreadTokenPseudo || token == kEffectiveTokenPseudo) {
        bool impersonating = false;
        id = m_security->effective_identity(impersonating);
        if (token == kThreadTokenPseudo && !impersonating) return fail(ERROR_NO_TOKEN);
    } else {
        if (m_security->handle_table().get_type(token) != HandleType::Token) {
            return fail(error_codes::ERROR_INVALID_HANDLE);
        }
        if (!m_security->token_has_access(token, TOKEN_QUERY)) return fail(ERROR_ACCESS_DENIED);
        id = m_security->token_identity(token);
    }
    if (manager.compute_dynamic_groups != 0) {
        report_dynamic_groups_once();
        return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    }
    u64 handle = 0;
    {
        std::lock_guard lock(m_mutex);
        handle = new_handle();
        m_contexts[handle] = {rm, principal_from(id)};
    }
    (void)m.write_ptr(out, handle);
    m.set_return(1);
}

// BOOL AuthzInitializeContextFromSid(DWORD Flags, PSID UserSid,
//     AUTHZ_RESOURCE_MANAGER_HANDLE, PLARGE_INTEGER, LUID Identifier,
//     PVOID DynamicGroupArgs, PAUTHZ_CLIENT_CONTEXT_HANDLE) -- stdcall 32.
// Measured: a NULL handle pointer is ERROR_INVALID_PARAMETER; otherwise the
// handle is NULLed first, then a NULL resource manager or SID is
// ERROR_INVALID_PARAMETER and an invalid SID ERROR_INVALID_SID with
// AUTHZ_SKIP_TOKEN_GROUPS, else ERROR_INVALID_PARAMETER; undefined flags are
// ignored. AUTHZ_SKIP_TOKEN_GROUPS: the context holds just the SID. Without
// it, a local account gets the groups of its S4U logon -- Everyone, Users,
// Administrators when the account is one, Authenticated Users (measured:
// aca_me_a 0x6000f, no Local, Interactive or logon-type groups); LocalSystem
// gets Everyone, Administrators and Authenticated Users (aca_sys_a 0x6008d);
// any other well-known SID only itself (aca_world_a, aca_adm_a); an account
// SID the machine does not know is ERROR_NONE_MAPPED. AUTHZ_REQUIRE_S4U_LOGON
// with an account is ERROR_NOT_SUPPORTED. Privileges of a SID context are
// never enabled (AUTHZ_COMPUTE_PRIVILEGES: acc_mpriv_k). Success sets the
// last error to 0.
void AuthzManager::initialize_context_from_sid(Marshaler& m) {
    const u32 flags = m.arg32(0);
    const GuestAddr sid_ptr = m.arg_ptr(1);
    const u64 rm = m.arg(2);
    (void)m.arg_ptr(3);
    (void)m.arg_ptr(after_luid(m, 5));
    const GuestAddr out = m.arg_ptr(after_luid(m, 6));
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (out == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    (void)m.write_ptr(out, 0);
    if (rm == 0 || sid_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    ResourceManager manager;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_resource_managers.find(rm);
        if (it == m_resource_managers.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        manager = it->second;
    }
    const auto sid = read_sid(m, sid_ptr);
    const bool skip = (flags & AUTHZ_SKIP_TOKEN_GROUPS) != 0;
    if (!sid) return fail(skip ? ERROR_INVALID_SID : error_codes::ERROR_INVALID_PARAMETER);

    Principal p;
    p.user = *sid;
    if (!skip) {
        static const std::vector<u8> kWorld = sid_of("S-1-1-0"), kUsers = sid_of("S-1-5-32-545"),
                                     kAdmins = sid_of("S-1-5-32-544"),
                                     kAuthenticated = sid_of("S-1-5-11"),
                                     kSystem = sid_of("S-1-5-18");
        constexpr u32 kGroup = 0x7;  // SE_GROUP_MANDATORY | ENABLED_BY_DEFAULT | ENABLED
        const bool local_account = *sid == SecurityStubs::synthetic_sid();
        const bool system = *sid == kSystem;
        const bool account_sid = sid->size() >= 12 && (*sid)[1] >= 1 && (*sid)[7] == 5 &&
                                 (*sid)[8] == 21 && (*sid)[9] == 0 && (*sid)[10] == 0 &&
                                 (*sid)[11] == 0;   // S-1-5-21-...
        if (local_account || system) {
            if ((flags & AUTHZ_REQUIRE_S4U_LOGON) != 0) return fail(error_codes::ERROR_NOT_SUPPORTED);
            bool admin = system;
            if (local_account && m_security != nullptr) {
                const auto id = m_security->token_identity(kProcessTokenPseudo);
                admin = std::any_of(id.groups.begin(), id.groups.end(),
                                    [](const auto& g) { return g.sid == kAdmins; });
            }
            p.groups.push_back({kWorld, kGroup});
            if (local_account) p.groups.push_back({kUsers, kGroup});
            if (admin) p.groups.push_back({kAdmins, kGroup});
            p.groups.push_back({kAuthenticated, kGroup});
        } else if (account_sid) {
            return fail(ERROR_NONE_MAPPED);
        }
    }
    if (manager.compute_dynamic_groups != 0) {
        report_dynamic_groups_once();
        return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    }
    u64 handle = 0;
    {
        std::lock_guard lock(m_mutex);
        handle = new_handle();
        m_contexts[handle] = {rm, std::move(p)};
    }
    (void)m.write_ptr(out, handle);
    set_last_error(0);
    m.set_return(1);
}

// BOOL AuthzFreeContext(AUTHZ_CLIENT_CONTEXT_HANDLE) -- stdcall 4.
// Measured: NULL is ERROR_INVALID_PARAMETER; success leaves the last error.
void AuthzManager::free_context(Marshaler& m) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(m_mutex);
    if (handle == 0 || m_contexts.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void AuthzManager::check_and_reply(Marshaler& m, const ClientContext& context,
                                   std::vector<Descriptor> descriptors, GuestAddr request,
                                   GuestAddr reply, GuestAddr results_out, bool cached) {
    const bool is64 = m.cpu_is_64bit();
    const u32 ps = is64 ? 8u : 4u;
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (request == 0 || reply == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    // AUTHZ_ACCESS_REQUEST {DesiredAccess; PrincipalSelfSid;
    // ObjectTypeList; ObjectTypeListLength; OptionalArguments} and
    // AUTHZ_ACCESS_REPLY {ResultListLength; GrantedAccessMask;
    // SaclEvaluationResults; Error} (authz.h; 40/32 bytes x64, 20/16 x86).
    const u32 desired = m.read_u32(request).value_or(0);
    const GuestAddr self_ptr = static_cast<GuestAddr>(m.read_ptr(request + ps).value_or(0));
    const GuestAddr list_ptr = static_cast<GuestAddr>(m.read_ptr(request + 2 * ps).value_or(0));
    const u32 list_length = m.read_u32(request + 3 * ps).value_or(0);
    const u32 result_length = m.read_u32(reply).value_or(0);
    const GuestAddr granted_ptr = static_cast<GuestAddr>(m.read_ptr(reply + ps).value_or(0));
    const GuestAddr error_ptr = static_cast<GuestAddr>(m.read_ptr(reply + 3 * ps).value_or(0));

    std::vector<u8> principal_self;
    if (self_ptr != 0) {
        const auto sid = read_sid(m, self_ptr);
        if (!sid) return fail(error_codes::ERROR_INVALID_PARAMETER);
        principal_self = *sid;
    }
    // OBJECT_TYPE_LIST {WORD Level; WORD Sbz; GUID* ObjectType}: the first
    // entry is the object (level 0), each later one at most one level below
    // the previous (measured: a list starting at level 1 is
    // ERROR_INVALID_PARAMETER).
    std::vector<ObjectType> types;
    if (list_ptr != 0 && list_length != 0) {
        const u32 entry = is64 ? 16u : 8u;
        for (u32 i = 0; i < list_length; ++i) {
            ObjectType t;
            t.level = m.read_u16(list_ptr + i * entry).value_or(0xFFFF);
            const GuestAddr guid = static_cast<GuestAddr>(m.read_ptr(list_ptr + i * entry + ps).value_or(0));
            const u16 previous = types.empty() ? 0 : types.back().level;
            if (guid == 0 || t.level > kAccessMaxLevel || (i == 0 && t.level != 0) ||
                (i != 0 && (t.level == 0 || t.level > previous + 1)) ||
                m.memory().read_bytes(guid, t.guid.data(), 16).is_err()) {
                return fail(error_codes::ERROR_INVALID_PARAMETER);
            }
            types.push_back(t);
        }
    }
    std::vector<u32> granted, errors;
    const u32 error = evaluate(context.principal, desired, principal_self, types, descriptors,
                               granted, errors);
    if (error != 0) return fail(error);
    // The reply holds one entry, or one per object type (measured:
    // ResultListLength 1 with a two-type list reports the object, 2 without
    // a list and 3 with a two-type list are ERROR_INVALID_PARAMETER, 0
    // succeeds and writes nothing).
    const usize count = result_length == 0 ? 0
                      : result_length == 1 ? 1
                      : (result_length == types.size() ? types.size() : usize{0xFFFFFFFF});
    if (count == 0xFFFFFFFF) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (count != 0 && (granted_ptr == 0 || error_ptr == 0)) return fail(error_codes::ERROR_INVALID_PARAMETER);
    for (usize i = 0; i < count; ++i) {
        (void)m.write_u32(granted_ptr + i * 4, granted[i]);
        (void)m.write_u32(error_ptr + i * 4, errors[i]);
    }
    if (results_out != 0) {
        u64 handle = 0;
        {
            std::lock_guard lock(m_mutex);
            handle = new_handle();
            m_results[handle] = {context, std::move(descriptors)};
        }
        (void)m.write_ptr(results_out, handle);
    }
    // Success sets the last error to 0, except a check that asks for no
    // access at all, and AuthzCachedAccessCheck, which leave it (measured).
    if (desired != 0 && !cached) set_last_error(0);
    m.set_return(1);
}

// BOOL AuthzAccessCheck(DWORD Flags, AUTHZ_CLIENT_CONTEXT_HANDLE,
//     PAUTHZ_ACCESS_REQUEST, AUTHZ_AUDIT_EVENT_HANDLE, PSECURITY_DESCRIPTOR,
//     PSECURITY_DESCRIPTOR* OptionalSecurityDescriptorArray, DWORD Count,
//     PAUTHZ_ACCESS_REPLY, PAUTHZ_ACCESS_CHECK_RESULTS_HANDLE) -- stdcall 36.
// Measured rules (ac*_ rows): no owner in the descriptor fails before a
// generic DesiredAccess does (both ERROR_INVALID_PARAMETER /
// ERROR_GENERIC_NOT_MAPPED, nothing written); a group is not required; a
// denial is TRUE with Error[i] = ERROR_ACCESS_DENIED and GrantedAccessMask
// 0; ACCESS_SYSTEM_SECURITY without SeSecurityPrivilege reports
// ERROR_PRIVILEGE_NOT_HELD; the optional descriptors' DACLs follow the
// primary one; PrincipalSelfSid stands in for S-1-5-10; generic bits in an
// ACE are not mapped; Flags (AUTHZ_ACCESS_CHECK_NO_DEEP_COPY_SD and any
// other value) change nothing, because the results handle always keeps its
// own copy. SaclEvaluationResults is never written: Vitreo audits nothing,
// and no AUTHZ_AUDIT_EVENT_HANDLE can exist (AuthzInitializeObjectAccess-
// AuditEvent is not provided), so one is ERROR_INVALID_HANDLE.
void AuthzManager::access_check(Marshaler& m) {
    (void)m.arg32(0);
    const u64 context_handle = m.arg(1);
    const GuestAddr request = m.arg_ptr(2);
    const u64 audit_event = m.arg(3);
    const GuestAddr sd_ptr = m.arg_ptr(4);
    const GuestAddr optional = m.arg_ptr(5);
    const u32 optional_count = m.arg32(6);
    const GuestAddr reply = m.arg_ptr(7);
    const GuestAddr results_out = m.arg_ptr(8);
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    ClientContext context;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_contexts.find(context_handle);
        if (it == m_contexts.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        context = it->second;
    }
    if (sd_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (audit_event != 0) return fail(error_codes::ERROR_INVALID_HANDLE);
    if (optional_count != 0 && optional == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    std::vector<Descriptor> descriptors;
    auto capture = [&](GuestAddr at) -> bool {
        sddl::SdView view;
        if (at == 0 || sddl::capture_guest_sd(m, at, view) != 0) return false;
        descriptors.push_back({view.owner, view.dacl_present, view.dacl_null, view.dacl});
        return true;
    };
    if (!capture(sd_ptr)) return fail(error_codes::ERROR_INVALID_SECURITY_DESCR);
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    for (u32 i = 0; i < optional_count; ++i) {
        const GuestAddr extra = static_cast<GuestAddr>(m.read_ptr(optional + i * ps).value_or(0));
        if (!capture(extra)) return fail(error_codes::ERROR_INVALID_SECURITY_DESCR);
    }
    check_and_reply(m, context, std::move(descriptors), request, reply, results_out, false);
}

// BOOL AuthzCachedAccessCheck(DWORD Flags, AUTHZ_ACCESS_CHECK_RESULTS_HANDLE,
//     PAUTHZ_ACCESS_REQUEST, AUTHZ_AUDIT_EVENT_HANDLE, PAUTHZ_ACCESS_REPLY)
// -- stdcall 20. The check of the AuthzAccessCheck that made the handle,
// for a new request; success leaves the last error (measured ac_cached).
void AuthzManager::cached_access_check(Marshaler& m) {
    (void)m.arg32(0);
    const u64 handle = m.arg(1);
    const GuestAddr request = m.arg_ptr(2);
    const u64 audit_event = m.arg(3);
    const GuestAddr reply = m.arg_ptr(4);
    CachedResults results;
    {
        std::lock_guard lock(m_mutex);
        auto it = m_results.find(handle);
        if (it == m_results.end()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        results = it->second;
    }
    if (audit_event != 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    check_and_reply(m, results.context, std::move(results.descriptors), request, reply, 0, true);
}

// BOOL AuthzFreeHandle(AUTHZ_ACCESS_CHECK_RESULTS_HANDLE) -- stdcall 4.
// Success leaves the last error (measured ac_free_handle).
void AuthzManager::free_handle(Marshaler& m) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(m_mutex);
    if (handle == 0 || m_results.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

} // namespace vitreo::winapi::authz
