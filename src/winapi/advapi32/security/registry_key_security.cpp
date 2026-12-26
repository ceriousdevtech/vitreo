// SPDX-License-Identifier: LGPL-2.1-only

/// @file registry_key_security.cpp
/// @brief Registry key descriptors and access checks; see the header for the
///        contract and its sources.

#include "winapi/advapi32/security/registry_key_security.hpp"
#include "vitreo/case_fold.hpp"

#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string_view>

namespace vitreo::winapi::inline advapi32 {

namespace {

constexpr u8 kObjectInherit = 0x01, kContainerInherit = 0x02, kNoPropagate = 0x04,
             kInheritOnly = 0x08, kInherited = 0x10;
constexpr u32 kKeyRead = 0x00020019u, kKeyWrite = 0x00020006u, kKeyExecute = 0x00020019u,
              kKeyAllAccess = 0x000F003Fu, kKeyCreateSubKey = 0x0004u,
              kMaximumAllowed = 0x02000000u, kAccessSystemSecurity = 0x01000000u;
constexpr u32 kErrorAccessDenied = 5, kErrorCallNotImplemented = 120,
              kErrorFileNotFound = 2, kErrorInvalidOwner = 1307;

/// tools/oracle_probe/reg_default_security_probe{,.x86}.expected: the keys
/// that carry their own descriptor on Windows 11 (physical paths, lower
/// case). "USER" stands for the token user's SID. HKEY_CLASSES_ROOT itself
/// reports HKLM\SOFTWARE\Classes's (hkcr = hklm_software_classes).
struct HiveDefault {
    const char* path;
    u16 control;   ///< ctl= in the probe (SE_SELF_RELATIVE and DACL_PRESENT included)
    const char* sddl;
};
#define VITREO_ALLRES "S-1-15-3-1024-1065365936-1281604716-3511738428-1654721687-432734479-3232135806-4053264122-3456934681"
constexpr HiveDefault kHiveDefaults[] = {
    {"hkey_local_machine", 0x8004,
     "O:SYG:SYD:(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;WD)(A;CI;KR;;;RC)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software", 0x9404,
     "O:BAG:SYD:PAI(A;CI;KR;;;BU)(A;CI;KA;;;BA)(A;CI;KA;;;SY)(A;CI;KA;;;CO)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software\\wow6432node", 0x8404,
     "O:SYG:SYD:AI(A;CIID;KR;;;BU)(A;CIID;KA;;;BA)(A;CIID;KA;;;SY)(A;CIIOID;KA;;;CO)(A;CIID;KR;;;AC)(A;CIID;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software\\classes", 0x9404,
     "O:SYG:SYD:PAI(A;;KR;;;BU)(A;CIIO;GR;;;BU)(A;;KA;;;BA)(A;CIIO;GA;;;BA)(A;;KA;;;SY)(A;CIIO;GA;;;SY)(A;;KA;;;SY)"
     "(A;CIIO;GA;;;CO)(A;;KR;;;AC)(A;CIIO;GR;;;AC)(A;;KR;;;" VITREO_ALLRES ")(A;CIIO;GR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software\\microsoft", 0x8004,
     "O:BAG:SYD:(A;CI;KR;;;BU)(A;CI;KA;;;BA)(A;CI;KA;;;SY)(A;;KA;;;BA)(A;CIIO;KA;;;CO)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software\\microsoft\\windows\\currentversion", 0x9404,
     "O:SYG:SYD:PAI(A;;KR;;;BU)(A;CIIO;GR;;;BU)(A;;KA;;;BA)(A;CIIO;GA;;;BA)(A;;KA;;;SY)(A;CIIO;GA;;;SY)(A;;KA;;;SY)"
     "(A;CIIO;GA;;;CO)(A;;KR;;;AC)(A;CIIO;GR;;;AC)(A;;KR;;;" VITREO_ALLRES ")(A;CIIO;GR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\software\\policies", 0x9404,
     "O:SYG:SYD:PAI(A;;KR;;;AU)(A;;KA;;;SY)(A;;KA;;;BA)(A;OICIIO;GR;;;AU)(A;OICIIO;GA;;;SY)(A;OICIIO;GA;;;BA)"
     "(A;;KR;;;AC)(A;OICIIO;GR;;;AC)(A;;KR;;;" VITREO_ALLRES ")(A;OICIIO;GR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\system", 0x9404,
     "O:BAG:SYD:PAI(A;CI;KR;;;BU)(A;CI;KA;;;BA)(A;CI;KA;;;SY)(A;CI;KA;;;CO)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\system\\currentcontrolset", 0x8004,
     "O:BAG:SYD:(A;CI;KR;;;BU)(A;CI;KA;;;BA)(A;CI;KA;;;SY)(A;;KA;;;BA)(A;CIIO;KA;;;CO)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_local_machine\\hardware", 0x8004,
     "O:SYG:SYD:(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;WD)(A;CI;KR;;;RC)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user", 0x9004,
     "O:BAG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;;KR;;;AC)(A;;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user\\software", 0x9004,
     "O:SYG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;;KR;;;AC)(A;;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user\\software\\classes", 0x9004,
     "O:SYG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;OICI;KR;;;AC)(A;OICI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user\\software\\microsoft", 0x9004,
     "O:SYG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;;KR;;;AC)(A;;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user\\environment", 0x9004,
     "O:SYG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;OICI;KR;;;AC)(A;OICI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_current_user\\control panel", 0x9004,
     "O:SYG:SYD:P(A;OICI;KA;;;USER)(A;OICI;KA;;;SY)(A;OICI;KA;;;BA)(A;OICI;KR;;;RC)(A;OICI;KR;;;AC)(A;OICI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_users", 0x8004,
     "O:SYG:SYD:(A;CI;KA;;;SY)(A;CI;KA;;;BA)(A;CI;KR;;;WD)(A;CI;KR;;;RC)(A;CI;KR;;;AC)(A;CI;KR;;;" VITREO_ALLRES ")"},
    {"hkey_users\\.default", 0x9404,
     "O:BAG:SYD:PAI(A;CI;KR;;;BU)(A;CI;KA;;;BA)(A;CI;KA;;;SY)(A;CI;KA;;;CO)(A;;KR;;;AC)(A;;KR;;;" VITREO_ALLRES ")"},
};
#undef VITREO_ALLRES

std::string lower_path(const capsule::Registry::KeyPath& path, usize count) {
    std::string out;
    for (usize i = 0; i < count && i < path.size(); ++i) {
        if (i) out.push_back('\\');
        for (wchar_t ch : path[i]) {
            out.push_back(static_cast<char>(ch < 0x80 ? ascii_lower(ch) : '?'));
        }
    }
    return out;
}

std::vector<u8> ace_sid(const std::vector<u8>& ace) {
    if (ace.size() < 16) return {};
    const usize size = 8 + 4u * ace[9];
    if (8 + size > ace.size()) return {};
    return {ace.begin() + 8, ace.begin() + 8 + static_cast<std::ptrdiff_t>(size)};
}

u32 ace_mask(const std::vector<u8>& ace) {
    u32 v = 0;
    if (ace.size() >= 8) std::memcpy(&v, ace.data() + 4, 4);
    return v;
}

std::vector<u8> ace_with(const std::vector<u8>& ace, u8 flags, u32 mask, const std::vector<u8>& sid) {
    std::vector<u8> out(8 + sid.size(), 0);
    out[0] = ace[0];
    out[1] = flags;
    out[2] = static_cast<u8>(out.size());
    out[3] = static_cast<u8>(out.size() >> 8);
    std::memcpy(out.data() + 4, &mask, 4);
    std::memcpy(out.data() + 8, sid.data(), sid.size());
    return out;
}

/// Plain ACE types: ACCESS_ALLOWED / DENIED / SYSTEM_AUDIT / ALARM.
bool plain_ace(const std::vector<u8>& ace) { return ace.size() >= 16 && ace[0] <= 3; }

std::vector<std::vector<u8>> explicit_aces(const std::vector<std::vector<u8>>& aces) {
    std::vector<std::vector<u8>> out;
    for (const auto& a : aces) {
        if (a.size() >= 2 && (a[1] & kInherited) == 0) out.push_back(a);
    }
    return out;
}

bool sd_parts(std::string_view sddl_text, named_sd::Parts& out) {
    std::vector<u8> sd;
    if (sddl::string_to_sd(sddl_text, sd) != error_codes::ERROR_SUCCESS) return false;
    return named_sd::parse_sd(sd, out);
}

} // namespace

u32 RegistryKeySecurity::map_key_generic(u32 mask) noexcept {
    constexpr u32 GR = 0x80000000u, GW = 0x40000000u, GE = 0x20000000u, GA = 0x10000000u;
    u32 out = mask & ~(GR | GW | GE | GA);
    if (mask & GR) out |= kKeyRead;
    if (mask & GW) out |= kKeyWrite;
    if (mask & GE) out |= kKeyExecute;
    if (mask & GA) out |= kKeyAllAccess;
    return out;
}

void RegistryKeySecurity::inherit_into(named_sd::Parts& child, const named_sd::Parts& parent,
                                       bool force_auto) {
    const bool auto_mode = force_auto || (parent.control & named_sd::kSeDaclAutoInherited) != 0;
    child.dacl_present = true;
    child.control = static_cast<u16>(
        (child.control & ~named_sd::kSeDaclAutoInherited) |
        (auto_mode ? named_sd::kSeDaclAutoInherited : 0));
    if (!parent.dacl_present || parent.dacl_null) return;   // nothing to inherit

    const std::vector<u8> creator_owner{1, 1, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0};
    const std::vector<u8> creator_group{1, 1, 0, 0, 0, 0, 0, 3, 1, 0, 0, 0};
    const u8 id = auto_mode ? kInherited : 0;
    const usize first_inherited = child.dacl.size();
    auto push = [&](std::vector<u8> ace) {
        if (auto_mode) {
            const auto sid = ace_sid(ace);
            const u32 mask = ace_mask(ace);
            const u8 flags = static_cast<u8>(ace[1] & ~kInherited);
            for (usize i = first_inherited; i < child.dacl.size(); ++i) {
                const auto& kept = child.dacl[i];
                const u8 kept_flags = static_cast<u8>(kept[1] & ~kInherited);
                if (kept[0] == ace[0] && ace_mask(kept) == mask && ace_sid(kept) == sid &&
                    (flags & ~kept_flags) == 0) {
                    return;   // already granted by an earlier inherited ACE
                }
            }
        }
        child.dacl.push_back(std::move(ace));
    };
    for (const auto& ace : parent.dacl) {
        if (!plain_ace(ace)) continue;
        const u8 flags = ace[1];
        if ((flags & (kObjectInherit | kContainerInherit)) == 0) continue;
        bool effective = false, propagate = false;
        u8 keep = 0;
        if (flags & kContainerInherit) {
            effective = true;
            if ((flags & kNoPropagate) == 0) {
                propagate = true;
                keep = static_cast<u8>(flags & (kObjectInherit | kContainerInherit));
            }
        } else {   // OBJECT_INHERIT only: an inherit-only copy for objects below
            if (flags & kNoPropagate) continue;
            propagate = true;
            keep = kObjectInherit;
        }
        const auto sid = ace_sid(ace);
        const bool creator = sid == creator_owner || sid == creator_group;
        const u32 mask = ace_mask(ace);
        const bool generic = map_key_generic(mask) != mask;
        if (effective && propagate && !creator && !generic) {
            push(ace_with(ace, static_cast<u8>(keep | id), mask, sid));
            continue;
        }
        if (effective) {
            const auto& who = !creator ? sid : (sid == creator_owner ? child.owner : child.group);
            if (!who.empty()) push(ace_with(ace, id, map_key_generic(mask), who));
        }
        if (propagate) {
            const u8 io = auto_mode ? static_cast<u8>(keep | kInheritOnly | kInherited)
                                    : static_cast<u8>(flags | kInheritOnly);
            push(ace_with(ace, io, mask, sid));
        }
    }
}

bool RegistryKeySecurity::hive_default(const KeyPath& path, named_sd::Parts& out) {
    const std::string key = lower_path(path, path.size());
    for (const auto& entry : kHiveDefaults) {
        if (key != entry.path) continue;
        std::string text = entry.sddl;
        const std::string user = sddl::sid_to_string(m_stubs.principal().user);
        for (usize at = text.find("USER"); at != std::string::npos; at = text.find("USER", at)) {
            text.replace(at, 4, user);
            at += user.size();
        }
        if (!sd_parts(text, out)) return false;
        out.control = static_cast<u16>(entry.control &
                                       (named_sd::kSeDaclAutoInherited | named_sd::kSeDaclProtected));
        return true;
    }
    return false;
}

bool RegistryKeySecurity::effective(const KeyPath& path, named_sd::Parts& out) {
    const auto chain = m_registry.security_chain(path);
    if (!chain.has_value() || chain->size() != path.size()) return false;
    // The deepest key with a descriptor of its own, then inheritance down.
    usize base = path.size();
    named_sd::Parts parts;
    for (usize i = path.size(); i-- > 0;) {
        if (!(*chain)[i].empty() && named_sd::parse_sd((*chain)[i], parts)) { base = i; break; }
        if (hive_default(KeyPath(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(i) + 1), parts)) {
            base = i;
            break;
        }
    }
    if (base == path.size()) return false;
    for (usize i = base + 1; i < path.size(); ++i) {
        named_sd::Parts child;
        child.owner = parts.owner;
        child.group = parts.group;
        inherit_into(child, parts);
        parts = std::move(child);
    }
    out = std::move(parts);
    return true;
}

u32 RegistryKeySecurity::access(const named_sd::Parts& sd, u32 desired, u32& granted) {
    object_access::Descriptor descriptor;
    descriptor.owner = sd.owner;
    if (sd.dacl_present && !sd.dacl_null) descriptor.dacl = named_sd::build_acl(sd.dacl_revision, sd.dacl);
    const object_access::Token token = m_stubs.effective_object_token();
    const auto result = object_access::evaluate(descriptor, token, desired, kKeyAllAccess, kKeyRead,
                                                kKeyWrite, kKeyExecute, granted);
    switch (result) {
    case object_access::Result::Granted: return error_codes::ERROR_SUCCESS;
    case object_access::Result::Denied: return kErrorAccessDenied;
    case object_access::Result::Unsupported: {
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!RegOpenKeyEx: key descriptor with a "
                                 "mandatory-label policy or ACE type the access check cannot evaluate\n");
        });
        return kErrorCallNotImplemented;
    }
    case object_access::Result::Invalid: return kErrorAccessDenied;
    }
    return kErrorAccessDenied;
}

void RegistryKeySecurity::note_virtualization_gap(const KeyPath& path, u32 desired) {
    if (m_stubs.is_elevated() || path.size() < 2) return;
    if (lower_path(path, 2) != "hkey_local_machine\\software") return;
    // KEY_SET_VALUE, KEY_CREATE_SUB_KEY, KEY_CREATE_LINK, DELETE, WRITE_DAC, WRITE_OWNER.
    constexpr u32 kWriteRights = 0x0002u | 0x0004u | 0x0020u | 0x00010000u | 0x00040000u | 0x00080000u;
    if ((map_key_generic(desired) & kWriteRights) == 0) return;
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!RegOpenKeyEx: registry virtualization "
                             "(a non-elevated write under HKLM\\SOFTWARE is ERROR_ACCESS_DENIED; Windows "
                             "redirects a legacy process to VirtualStore)\n");
    });
}

u32 RegistryKeySecurity::check_open(const KeyPath& path, u32 desired, u32& granted) {
    if (m_registry.key_security_legacy()) {
        const u32 request = map_key_generic(desired & ~kMaximumAllowed);
        granted = (desired & kMaximumAllowed) ? (kKeyAllAccess | (request & kAccessSystemSecurity)) : request;
        return error_codes::ERROR_SUCCESS;
    }
    named_sd::Parts sd;
    if (!effective(path, sd)) return kErrorFileNotFound;
    const u32 e = access(sd, desired, granted);
    if (e == kErrorAccessDenied) note_virtualization_gap(path, desired);
    return e;
}

u32 RegistryKeySecurity::check_by_name(const KeyPath& path, u32 info, bool write) {
    info = named_sd::expand_info(info);
    u32 need = 0;
    if (write) {
        if (info & named_sd::kDacl) need |= 0x00040000u;                                    // WRITE_DAC
        if (info & (named_sd::kOwner | named_sd::kGroup | named_sd::kLabel)) need |= 0x00080000u; // WRITE_OWNER
    } else if (info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl | named_sd::kLabel)) {
        need |= 0x00020000u;                                                              // READ_CONTROL
    }
    if (info & named_sd::kSacl) need |= kAccessSystemSecurity;
    if (need == 0) return error_codes::ERROR_SUCCESS;
    u32 granted = 0;
    return check_open(path, need, granted);
}

u32 RegistryKeySecurity::check_create(const KeyPath& parent, u32 desired,
                                      const std::vector<u8>& creator_sd,
                                      std::vector<u8>& new_sd, u32& granted) {
    new_sd.clear();
    named_sd::Parts parent_sd;
    if (!effective(parent, parent_sd)) return kErrorFileNotFound;
    if (!m_registry.key_security_legacy()) {
        u32 parent_granted = 0;
        if (const u32 e = access(parent_sd, kKeyCreateSubKey, parent_granted); e != error_codes::ERROR_SUCCESS) {
            if (e == kErrorAccessDenied) note_virtualization_gap(parent, kKeyCreateSubKey);
            return e;
        }
    }
    // The creator gets the access it asked for on a key it creates.
    const u32 request = map_key_generic(desired & ~kMaximumAllowed);
    granted = (desired & kMaximumAllowed) ? kKeyAllAccess : request;
    if (creator_sd.empty()) return error_codes::ERROR_SUCCESS;   // inherits dynamically

    named_sd::Parts creator;
    if (!named_sd::parse_sd(creator_sd, creator)) return error_codes::ERROR_INVALID_PARAMETER;
    const named_sd::Principal who = m_stubs.principal();
    named_sd::Parts child;
    child.owner = creator.owner.empty() ? who.user : creator.owner;
    if (!creator.owner.empty() && creator.owner != who.user && !who.has_restore_privilege &&
        std::find(who.owner_groups.begin(), who.owner_groups.end(), creator.owner) == who.owner_groups.end()) {
        return kErrorInvalidOwner;
    }
    // TokenPrimaryGroup: BUILTIN\Users for the synthetic token.
    child.group = creator.group.empty()
        ? std::vector<u8>{1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x21, 0x02, 0, 0}
        : creator.group;
    if (creator.dacl_present) {
        child.dacl_null = creator.dacl_null;
        child.dacl_revision = creator.dacl_revision;
        child.dacl = explicit_aces(creator.dacl);
        child.control = static_cast<u16>(creator.control & named_sd::kSeDaclProtected);
        if (!creator.dacl_null && (creator.control & named_sd::kSeDaclProtected) == 0 &&
            (parent_sd.control & named_sd::kSeDaclAutoInherited) != 0) {
            inherit_into(child, parent_sd);
        } else {
            child.dacl_present = true;
            if (parent_sd.control & named_sd::kSeDaclAutoInherited) child.control |= named_sd::kSeDaclAutoInherited;
        }
    } else {
        inherit_into(child, parent_sd);
    }
    child.sacl = creator.sacl;
    child.sacl_present = creator.sacl_present;
    new_sd = named_sd::build_sd(child, named_sd::kOwner | named_sd::kGroup | named_sd::kDacl |
                                           named_sd::kSaclClasses);
    return error_codes::ERROR_SUCCESS;
}

u32 RegistryKeySecurity::store_low_level(const KeyPath& path, const named_sd::Parts& parts) {
    named_sd::Parts before;
    if (!effective(path, before)) return error_codes::ERROR_INVALID_HANDLE;
    // Subkeys keep what they inherited (RegSetKeySecurity does not propagate):
    // the unstored ones get a snapshot of it.
    for (const auto& name : m_registry.child_names_at(path)) {
        KeyPath child = path;
        child.push_back(name);
        const auto stored = m_registry.security_at(child);
        if (!stored.has_value() || !stored->empty()) continue;
        named_sd::Parts snapshot;
        if (!effective(child, snapshot)) continue;
        (void)m_registry.set_security_at(
            child, named_sd::build_sd(snapshot, named_sd::kOwner | named_sd::kGroup | named_sd::kDacl |
                                                    named_sd::kSaclClasses));
    }
    if (m_registry.set_security_at(path, named_sd::build_sd(parts, named_sd::kOwner | named_sd::kGroup |
                                                                       named_sd::kDacl | named_sd::kSaclClasses))
            .is_err()) {
        return error_codes::ERROR_INVALID_HANDLE;
    }
    return error_codes::ERROR_SUCCESS;
}

u32 RegistryKeySecurity::set_aclapi(const KeyPath& path, u32 info, const named_sd::Parts& in) {
    info = named_sd::expand_info(info);
    if (const u32 e = check_by_name(path, info, true); e != error_codes::ERROR_SUCCESS) return e;
    named_sd::Parts cur;
    if (!effective(path, cur)) return error_codes::ERROR_INVALID_HANDLE;
    const named_sd::Principal who = m_stubs.principal();
    if (const u32 e = named_sd::merge_components(cur, info, in, who); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    if (info & named_sd::kDacl) {
        // The caller's explicit ACEs; inherited ones come from the parent
        // (after_aclapi_b keeps IU explicit, the parent's as INHERITED_ACE).
        if (!cur.dacl_null) cur.dacl = explicit_aces(cur.dacl);
        named_sd::Parts parent;
        if (!cur.dacl_null && (cur.control & named_sd::kSeDaclProtected) == 0 && path.size() > 1 &&
            effective(KeyPath(path.begin(), path.end() - 1), parent)) {
            const u16 control = cur.control;
            inherit_into(cur, parent, true);
            cur.control = static_cast<u16>(control | named_sd::kSeDaclAutoInherited);
        }
    }
    if (m_registry.set_security_at(path, named_sd::build_sd(cur, named_sd::kOwner | named_sd::kGroup |
                                                                     named_sd::kDacl | named_sd::kSaclClasses))
            .is_err()) {
        return error_codes::ERROR_INVALID_HANDLE;
    }
    if (info & named_sd::kDacl) {
        usize budget = 100000;
        propagate(path, cur, budget);
    }
    return error_codes::ERROR_SUCCESS;
}

void RegistryKeySecurity::propagate(const KeyPath& path, const named_sd::Parts& parent, usize& budget) {
    for (const auto& name : m_registry.child_names_at(path)) {
        if (budget == 0) return;
        --budget;
        KeyPath child = path;
        child.push_back(name);
        const auto stored = m_registry.security_at(child);
        if (!stored.has_value()) continue;
        named_sd::Parts parts;
        if (!stored->empty() && named_sd::parse_sd(*stored, parts)) {
            if (parts.dacl_present && !parts.dacl_null &&
                (parts.control & named_sd::kSeDaclProtected) == 0) {
                parts.dacl = explicit_aces(parts.dacl);
                inherit_into(parts, parent, true);
                (void)m_registry.set_security_at(
                    child, named_sd::build_sd(parts, named_sd::kOwner | named_sd::kGroup |
                                                         named_sd::kDacl | named_sd::kSaclClasses));
            }
        } else if (!hive_default(child, parts)) {
            // Unstored: it inherits dynamically; its subkeys may store theirs.
            parts.owner = parent.owner;
            parts.group = parent.group;
            inherit_into(parts, parent);
        }
        propagate(child, parts, budget);
    }
}

void SecurityStubs::attach_registry(RegistryThunks& registry) {
    if (m_registry == &registry && m_key_security) return;
    m_registry = &registry;
    m_key_security = std::make_shared<RegistryKeySecurity>(*this, registry.capsule_registry());
    registry.set_key_security(m_key_security.get());
}

} // namespace vitreo::winapi::advapi32
