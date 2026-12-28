// SPDX-License-Identifier: LGPL-2.1-only

/// @file named_security.cpp
/// @brief Security-descriptor model behind Get/SetNamedSecurityInfoW.
///
/// See named_security.hpp for the measured Windows contract. ACE layouts and
/// inheritance flags follow winnt.h (ACE_HEADER, *_INHERIT_ACE) and Learn
/// "ACE Inheritance Rules" (CREATOR OWNER/GROUP substitution, generic-right
/// mapping on the effective copy, inherit-only copy kept for containers).

#include "winapi/advapi32/security/named_security.hpp"

#include "capsule/env/env_store.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/win32_full_path.hpp"
#include "winapi/advapi32/security/sddl.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::named_sd {

namespace {

constexpr u8 OBJECT_INHERIT_ACE = 0x01;
constexpr u8 CONTAINER_INHERIT_ACE = 0x02;
constexpr u8 NO_PROPAGATE_INHERIT_ACE = 0x04;
constexpr u8 INHERIT_ONLY_ACE = 0x08;
constexpr u8 INHERITED_ACE = 0x10;

constexpr u8 ACCESS_ALLOWED_ACE_TYPE = 0x00;
constexpr u8 ACCESS_DENIED_ACE_TYPE = 0x01;

constexpr u32 FILE_ALL_ACCESS = 0x001F01FFu;

u32 rd32(std::span<const u8> b, usize off) {
    u32 v = 0;
    std::memcpy(&v, b.data() + off, 4);
    return v;
}
void wr32(std::vector<u8>& b, usize off, u32 v) { std::memcpy(b.data() + off, &v, 4); }
u16 rd16(std::span<const u8> b, usize off) {
    return static_cast<u16>(b[off] | (b[off + 1] << 8));
}

usize sid_size(std::span<const u8> b, usize off) {
    if (off + 8 > b.size()) return 0;
    const usize n = 8 + 4u * b[off + 1];
    return off + n <= b.size() ? n : 0;
}

/// Offset of the SID inside an ACE (object ACEs carry a Flags DWORD and
/// optional GUIDs before it).
usize ace_sid_offset(std::span<const u8> ace) {
    const u8 type = ace[0];
    const bool object_ace = type == 0x05 || type == 0x06 || type == 0x07 ||
                            type == 0x08 || type == 0x0B || type == 0x0C ||
                            type == 0x0F || type == 0x10;
    if (!object_ace) return 8;
    const u32 flags = rd32(ace, 8);
    usize off = 12;
    if (flags & 1) off += 16; // ACE_OBJECT_TYPE_PRESENT
    if (flags & 2) off += 16; // ACE_INHERITED_OBJECT_TYPE_PRESENT
    return off;
}

std::vector<u8> ace_sid(const std::vector<u8>& ace) {
    const usize off = ace_sid_offset(ace);
    const usize n = sid_size(ace, off);
    return n == 0 ? std::vector<u8>{}
                  : std::vector<u8>(ace.begin() + off, ace.begin() + off + n);
}

std::vector<u8> ace_with_sid(const std::vector<u8>& ace, const std::vector<u8>& sid) {
    const usize off = ace_sid_offset(ace);
    const usize old = sid_size(ace, off);
    std::vector<u8> out(ace.begin(), ace.begin() + off);
    out.insert(out.end(), sid.begin(), sid.end());
    out.insert(out.end(), ace.begin() + off + old, ace.end());
    const u16 size = static_cast<u16>(out.size());
    out[2] = static_cast<u8>(size);
    out[3] = static_cast<u8>(size >> 8);
    return out;
}

std::vector<u8> encode_sid(u8 authority, std::initializer_list<u32> subs) {
    std::vector<u8> s(8 + 4 * subs.size(), 0);
    s[0] = 1;
    s[1] = static_cast<u8>(subs.size());
    s[7] = authority;
    usize i = 0;
    for (u32 v : subs) {
        std::memcpy(s.data() + 8 + 4 * i, &v, 4);
        ++i;
    }
    return s;
}

std::vector<u8> make_ace(u8 type, u8 flags, u32 mask, const std::vector<u8>& sid) {
    std::vector<u8> ace(8 + sid.size(), 0);
    ace[0] = type;
    ace[1] = flags;
    const u16 size = static_cast<u16>(ace.size());
    ace[2] = static_cast<u8>(size);
    ace[3] = static_cast<u8>(size >> 8);
    wr32(ace, 4, mask);
    std::memcpy(ace.data() + 8, sid.data(), sid.size());
    return ace;
}

/// FILE_GENERIC_* mapping (winnt.h) applied to an effective inherited ACE.
u32 map_file_generic(u32 mask) {
    constexpr u32 GR = 0x80000000u, GW = 0x40000000u, GE = 0x20000000u, GA = 0x10000000u;
    u32 out = mask & ~(GR | GW | GE | GA);
    if (mask & GR) out |= 0x00120089u;
    if (mask & GW) out |= 0x00120116u;
    if (mask & GE) out |= 0x001200A0u;
    if (mask & GA) out |= FILE_ALL_ACCESS;
    return out;
}

bool mask_bearing(u8 type) {
    // Every standard ACE type stores its ACCESS_MASK at +4.
    return type <= 0x14;
}

constexpr u32 kGenericBits = 0xF0000000u;

/// `earlier` already grants (or denies) everything `later` would: same
/// type and SID, and its mask covers `later`'s.
bool covers(const std::vector<u8>& earlier, const std::vector<u8>& later) {
    if (earlier[0] != later[0] || ace_sid(earlier) != ace_sid(later)) return false;
    const u32 mask = rd32(later, 4);
    return (rd32(earlier, 4) & mask) == mask;
}

/// The ACEs a new child inherits from `parent` (Learn "ACE Inheritance
/// Rules", plus the rules measured by file_security_probe, x86 = x64,
/// limited = elevated token):
///  - a file takes OBJECT_INHERIT ACEs; a directory takes CONTAINER_INHERIT
///    ACEs as effective ACEs and passes OI/CI on unless NO_PROPAGATE; an
///    OI-only ACE reaches a directory only as an INHERIT_ONLY copy;
///  - the effective copy of a CREATOR OWNER / CREATOR GROUP ACE names the
///    child's owner / group, and its generic rights are mapped; such an ACE
///    (or one with generic rights) that also propagates becomes two ACEs,
///    the effective one first ("d": (A;ID;FA;;;TU)(A;OICIIOID;GA;;;CO));
///    otherwise one ACE serves both ("d": (A;OICIID;FA;;;SY));
///  - an effective ACE whose rights an earlier inherited ACE of the same
///    type and SID that applies to the child already covers is dropped; a
///    propagating one then keeps only its INHERIT_ONLY copy (elevated
///    "f"/"d": CREATOR OWNER -> BA makes the later BA ACE redundant, dropped
///    on the file, (A;OICIIOID;FA;;;BA) on the directory; limited
///    "named_d_dd": (A;OICIID;FA;;;BU) covers the FR the CIIO BU ACE would
///    add). Explicit ACEs do not take part (tr_keep_a keeps both TU ACEs).
std::vector<std::vector<u8>> inherit_aces(const std::vector<std::vector<u8>>& parent,
                                          bool child_is_container,
                                          const std::vector<u8>& owner,
                                          const std::vector<u8>& group) {
    const auto creator_owner = encode_sid(3, {0});
    const auto creator_group = encode_sid(3, {1});
    std::vector<std::vector<u8>> out;
    auto duplicate = [&out](const std::vector<u8>& eff) {
        for (const auto& o : out) {
            if ((o[1] & INHERIT_ONLY_ACE) == 0 && mask_bearing(o[0]) && covers(o, eff)) return true;
        }
        return false;
    };
    for (const auto& ace : parent) {
        const u8 flags = ace[1];
        if ((flags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) == 0) continue;
        bool effective = false;
        bool propagate = false; // container keeps an inheritable copy
        u8 keep_flags = 0;
        if (!child_is_container) {
            if ((flags & OBJECT_INHERIT_ACE) == 0) continue;
            effective = true;
        } else if (flags & CONTAINER_INHERIT_ACE) {
            effective = true;
            if ((flags & NO_PROPAGATE_INHERIT_ACE) == 0) {
                propagate = true;
                keep_flags = flags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
            }
        } else { // OBJECT_INHERIT only: an inherit-only copy for grandchildren
            if (flags & NO_PROPAGATE_INHERIT_ACE) continue;
            propagate = true;
            keep_flags = OBJECT_INHERIT_ACE;
        }

        const auto sid = ace_sid(ace);
        const bool creator = sid == creator_owner || sid == creator_group;
        const u32 mask = mask_bearing(ace[0]) ? rd32(ace, 4) : 0;
        const bool generic = mask_bearing(ace[0]) && (mask & kGenericBits) != 0;

        std::vector<u8> eff;
        if (effective) {
            eff = creator ? ace_with_sid(ace, sid == creator_owner ? owner : group) : ace;
            eff[1] = INHERITED_ACE;
            if (mask_bearing(eff[0])) wr32(eff, 4, map_file_generic(mask));
            if (duplicate(eff)) {
                eff.clear();
                effective = false;
            }
        }
        if (effective && !creator && !generic && propagate) {
            auto copy = ace;
            copy[1] = static_cast<u8>(keep_flags | INHERITED_ACE);
            out.push_back(std::move(copy));
            continue;
        }
        if (effective) out.push_back(std::move(eff));
        if (propagate) {
            auto io = ace;
            io[1] = static_cast<u8>(keep_flags | INHERIT_ONLY_ACE | INHERITED_ACE);
            out.push_back(std::move(io));
        }
    }
    return out;
}

std::vector<std::vector<u8>> explicit_only(const std::vector<std::vector<u8>>& aces) {
    std::vector<std::vector<u8>> out;
    for (const auto& a : aces) {
        if ((a[1] & INHERITED_ACE) == 0) out.push_back(a);
    }
    return out;
}

std::string normalize(std::string path) {
    std::replace(path.begin(), path.end(), '/', '\\');
    while (path.size() > 3 && path.back() == '\\') path.pop_back();
    if (path.size() == 2 && path[1] == ':') path += '\\';
    if (!path.empty() && path[0] >= 'a' && path[0] <= 'z' && path.size() > 1 && path[1] == ':') {
        path[0] = static_cast<char>(path[0] - 'a' + 'A');
    }
    return path;
}

/// The fully qualified, normalized spelling of a caller's object name
/// (GetFullPathNameW against the process current directory; a "\\?\"
/// prefix names the same object).
std::string full_path(capsule::Vfs& vfs, const std::string& raw) {
    std::string path = raw;
    if (path.rfind("\\\\?\\", 0) == 0 || path.rfind("\\??\\", 0) == 0) path = path.substr(4);
    if (auto full = capsule::win32_full_path(path, vfs.cwd())) path = full->path;
    return normalize(std::move(path));
}

std::string parent_of(const std::string& path) {
    const usize slash = path.find_last_of('\\');
    if (slash == std::string::npos) return {};
    if (slash + 1 == path.size()) return {}; // "C:\" is a root
    if (slash == 2 && path.size() > 1 && path[1] == ':') return path.substr(0, 3);
    return path.substr(0, slash);
}

bool is_directory(capsule::Vfs& vfs, const std::string& path) {
    auto st = vfs.stat(path);
    return st.is_ok() &&
           (st.value().attributes & capsule::FileAttributes::Directory) !=
               capsule::FileAttributes::None;
}

const std::vector<u8>& owner_of(const Principal& who) {
    return who.owner.empty() ? who.user : who.owner;
}
const std::vector<u8>& group_of(const Principal& who) {
    return who.primary_group.empty() ? who.user : who.primary_group;
}

/// A root that is not part of the measured default tree (another drive):
/// SYSTEM, Administrators and the user with full, inheritable access.
Parts root_parts(const Principal& who) {
    Parts p;
    p.owner = owner_of(who);
    p.group = group_of(who);
    p.dacl_present = true;
    const u8 oi_ci = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
    p.dacl.push_back(make_ace(ACCESS_ALLOWED_ACE_TYPE, oi_ci, FILE_ALL_ACCESS, encode_sid(5, {18})));
    p.dacl.push_back(make_ace(ACCESS_ALLOWED_ACE_TYPE, oi_ci, FILE_ALL_ACCESS, encode_sid(5, {32, 544})));
    p.dacl.push_back(make_ace(ACCESS_ALLOWED_ACE_TYPE, oi_ci, FILE_ALL_ACCESS, who.user));
    return p;
}

u32 load_parts(capsule::Vfs& vfs, const std::string& path, Parts& out, bool& found) {
    std::vector<u8> bytes;
    u32 error = error_codes::ERROR_SUCCESS;
    if (!load_security_descriptor(vfs, path, bytes, found, error)) return error;
    if (found && !parse_sd(bytes, out)) return error_codes::ERROR_INVALID_SECURITY_DESCR;
    return error_codes::ERROR_SUCCESS;
}

u32 store_parts(capsule::Vfs& vfs, const std::string& path, const Parts& parts) {
    u32 error = error_codes::ERROR_SUCCESS;
    const auto bytes = build_sd(parts, kOwner | kGroup | kDacl | kSaclClasses);
    if (!store_security_descriptor(vfs, path, bytes, error)) return error;
    return error_codes::ERROR_SUCCESS;
}

/// Re-derive the inherited part of `child` from `parent` (aclapi
/// propagation). A protected DACL keeps its ACEs but gains
/// SE_DACL_AUTO_INHERITED (file_security_probe named_d_df: 0x9004 -> 0x9404).
void reinherit(Parts& child, const Parts& parent, bool child_is_container) {
    if (child.dacl_present && !child.dacl_null &&
        (child.control & kSeDaclProtected) == 0) {
        auto aces = explicit_only(child.dacl);
        auto inh = inherit_aces(parent.dacl_null ? std::vector<std::vector<u8>>{} : parent.dacl,
                                child_is_container, child.owner, child.group);
        aces.insert(aces.end(), inh.begin(), inh.end());
        child.dacl = std::move(aces);
    }
    if (child.dacl_present && !child.dacl_null) child.control |= kSeDaclAutoInherited;
    if ((child.control & kSeSaclProtected) == 0) {
        std::vector<std::vector<u8>> keep;
        std::vector<std::vector<u8>> parent_audit;
        for (const auto& a : child.sacl) {
            if (!(sacl_class_of(a[0]) == kSacl && (a[1] & INHERITED_ACE))) keep.push_back(a);
        }
        for (const auto& a : parent.sacl) {
            if (sacl_class_of(a[0]) == kSacl) parent_audit.push_back(a);
        }
        auto inh = inherit_aces(parent_audit, child_is_container, child.owner, child.group);
        keep.insert(keep.end(), inh.begin(), inh.end());
        if (!inh.empty()) child.sacl_present = true;
        child.sacl = std::move(keep);
    }
}

/// The descriptor an object created under `parent` by `who` receives when
/// the creator supplies no DACL (file_security_probe f, d, noinhf):
/// owner = TokenOwner, group = TokenPrimaryGroup, the inherited ACEs or,
/// when the parent passes nothing on, the token's default DACL (generic
/// rights mapped, no inheritance flags); SE_DACL_AUTO_INHERITED follows the
/// parent's (0x8404 under an auto-inherited parent, 0x8004 otherwise).
Parts created_under(const Parts& parent, bool is_container, const Principal& who) {
    Parts out;
    out.owner = owner_of(who);
    out.group = group_of(who);
    out.dacl_present = true;
    auto inh = inherit_aces(parent.dacl_null ? std::vector<std::vector<u8>>{} : parent.dacl,
                            is_container, out.owner, out.group);
    if (inh.empty()) {
        if (who.default_dacl_present) {
            for (auto ace : who.default_dacl) {
                if (mask_bearing(ace[0])) wr32(ace, 4, map_file_generic(rd32(ace, 4)));
                out.dacl.push_back(std::move(ace));
            }
        } else {
            out.dacl_null = true;
        }
    } else {
        out.dacl = std::move(inh);
    }
    if (parent.control & kSeDaclAutoInherited) out.control |= kSeDaclAutoInherited;
    std::vector<std::vector<u8>> parent_audit;
    for (const auto& a : parent.sacl) {
        if (sacl_class_of(a[0]) == kSacl) parent_audit.push_back(a);
    }
    auto sacl = inherit_aces(parent_audit, is_container, out.owner, out.group);
    if (!sacl.empty()) {
        out.sacl_present = true;
        out.sacl = std::move(sacl);
        if (parent.control & kSeSaclAutoInherited) out.control |= kSeSaclAutoInherited;
    }
    return out;
}

std::string upper_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return s;
}

std::string env_path(const wchar_t* name, const char* fallback) {
    const capsule::EnvStore env;
    const auto v = env.get(name);
    if (!v.has_value()) return fallback;
    std::string out;
    for (wchar_t c : *v) out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

/// The measured default tree (file_security_probe "tree ..." lines, Windows
/// 11 x64 and x86, raw ACE order). TI is NT SERVICE\TrustedInstaller, the
/// well-known service SID; TU is the capsule user. Capability-specific ACEs
/// (S-1-15-3-...) that Windows adds for in-box packaged apps are left out:
/// the capsule has no such apps.
constexpr const char* kTi = "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
constexpr const char* kSystemDirSddl =
    "O:TIG:TID:PAI(A;;FA;;;TI)(A;CIIO;GA;;;TI)(A;;0x1301bf;;;SY)(A;OICIIO;GA;;;SY)"
    "(A;;0x1301bf;;;BA)(A;OICIIO;GA;;;BA)(A;;0x1200a9;;;BU)(A;OICIIO;GXGR;;;BU)"
    "(A;OICIIO;GA;;;CO)(A;;0x1200a9;;;AC)(A;OICIIO;GXGR;;;AC)(A;;0x1200a9;;;S-1-15-2-2)"
    "(A;OICIIO;GXGR;;;S-1-15-2-2)";

struct DefaultEntry {
    std::string path;   // upper-case, normalized
    const char* sddl;   // TI / TU are substituted
};

std::vector<DefaultEntry> default_entries() {
    const std::string drive = upper_ascii(env_path(L"SystemDrive", "C:"));
    const std::string windows = upper_ascii(normalize(env_path(L"SystemRoot", "C:\\Windows")));
    const std::string profile = upper_ascii(normalize(env_path(L"USERPROFILE", "C:\\Users\\Default")));
    std::vector<DefaultEntry> e;
    // The profile root first: the capsule's profile may sit where Windows
    // keeps its template (C:\Users\Default).
    e.push_back({profile, "O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;TU)"});
    e.push_back({drive + "\\",
                 "O:TIG:TID:PAI(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1200a9;;;BU)"
                 "(A;OICIIO;SDGXGWGR;;;AU)(A;;LC;;;AU)"});
    for (const char* dir : {"\\PROGRAM FILES", "\\PROGRAM FILES (X86)",
                            "\\PROGRAM FILES\\COMMON FILES"}) {
        e.push_back({drive + dir, kSystemDirSddl});
    }
    for (const char* dir : {"", "\\SYSTEM32", "\\SYSWOW64", "\\FONTS"}) {
        e.push_back({windows + dir, kSystemDirSddl});
    }
    e.push_back({windows + "\\TEMP",
                 "O:SYG:SYD:PAI(A;CI;0x100026;;;BU)(A;;FA;;;BA)(A;OICIIO;GA;;;BA)(A;;FA;;;SY)"
                 "(A;OICIIO;GA;;;SY)(A;OICIIO;GA;;;CO)"});
    e.push_back({drive + "\\PROGRAMDATA",
                 "O:SYG:SYD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICIIO;GA;;;CO)"
                 "(A;OICI;0x1200a9;;;BU)(A;CI;DCLCRPCR;;;BU)"});
    e.push_back({drive + "\\PROGRAMDATA\\MICROSOFT",
                 "O:SYG:SYD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)"
                 "(A;OICI;0x1200a9;;;WD)"});
    e.push_back({drive + "\\USERS",
                 "O:SYG:SYD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200a9;;;BU)"
                 "(A;OICIIO;GXGR;;;BU)(A;;0x1200a9;;;WD)(A;OICIIO;GXGR;;;WD)"});
    e.push_back({drive + "\\USERS\\PUBLIC",
                 "O:SYG:SYD:PAI(A;OICI;FA;;;BA)(A;OICIIO;FA;;;CO)(A;OICI;FA;;;SY)"
                 "(A;OICIIO;0x1301ff;;;IU)(A;;0x1200af;;;IU)(A;OICIIO;0x1301ff;;;SU)"
                 "(A;;0x1200af;;;SU)(A;OICIIO;0x1301ff;;;S-1-5-3)(A;;0x1200af;;;S-1-5-3)"});
    // Windows' profile template, when the capsule profile is elsewhere.
    e.push_back({drive + "\\USERS\\DEFAULT",
                 "O:SYG:SYD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200a9;;;BU)"
                 "(A;OICIIO;GXGR;;;BU)(A;;0x1200a9;;;WD)(A;OICIIO;GXGR;;;WD)"});
    return e;
}

std::string substitute(const char* sddl, const Principal& who) {
    std::string text(sddl);
    auto replace_all = [&text](const std::string& from, const std::string& to) {
        for (usize pos = 0; (pos = text.find(from, pos)) != std::string::npos;) {
            text.replace(pos, from.size(), to);
            pos += to.size();
        }
    };
    replace_all(";TI)", std::string(";") + kTi + ")");
    replace_all("O:TI", std::string("O:") + kTi);
    replace_all("G:TI", std::string("G:") + kTi);
    replace_all(";TU)", ";" + sddl::sid_to_string(who.user) + ")");
    return text;
}

/// The effective descriptor and whether it is the object's own.
u32 effective_impl(capsule::Vfs& vfs, const std::string& path, const Principal& who,
                   Parts& out, bool& stored);

} // namespace

u32 sacl_class_of(u8 ace_type) noexcept {
    switch (ace_type) {
    case 0x11: return kLabel;       // SYSTEM_MANDATORY_LABEL_ACE_TYPE
    case 0x12: return kAttribute;   // SYSTEM_RESOURCE_ATTRIBUTE_ACE_TYPE
    case 0x13: return kScope;       // SYSTEM_SCOPED_POLICY_ID_ACE_TYPE
    case 0x14: return kTrustLabel;  // SYSTEM_PROCESS_TRUST_LABEL_ACE_TYPE
    default:   return kSacl;
    }
}

u32 expand_info(u32 info) noexcept {
    if (info & kBackup) {
        info |= kOwner | kGroup | kDacl | kSacl | kLabel | kAttribute | kScope;
    }
    return info;
}

bool parse_acl(std::span<const u8> acl, u8& revision,
               std::vector<std::vector<u8>>& aces) {
    if (acl.size() < 8) return false;
    revision = acl[0];
    const u16 size = rd16(acl, 2);
    const u16 count = rd16(acl, 4);
    if (size < 8 || size > acl.size()) return false;
    usize off = 8;
    aces.clear();
    for (u16 i = 0; i < count; ++i) {
        if (off + 4 > size) return false;
        const u16 ace_size = rd16(acl, off + 2);
        if (ace_size < 8 || off + ace_size > size) return false;
        aces.emplace_back(acl.begin() + off, acl.begin() + off + ace_size);
        off += ace_size;
    }
    return true;
}

std::vector<u8> build_acl(u8 revision, const std::vector<std::vector<u8>>& aces) {
    std::vector<u8> acl(8, 0);
    acl[0] = revision;
    for (const auto& a : aces) acl.insert(acl.end(), a.begin(), a.end());
    const u16 size = static_cast<u16>(acl.size());
    acl[2] = static_cast<u8>(size);
    acl[3] = static_cast<u8>(size >> 8);
    const u16 count = static_cast<u16>(aces.size());
    acl[4] = static_cast<u8>(count);
    acl[5] = static_cast<u8>(count >> 8);
    return acl;
}

bool parse_sd(std::span<const u8> sd, Parts& out) {
    if (sd.size() < 20 || sd[0] != 1) return false;
    out = Parts{};
    const u16 control = rd16(sd, 2);
    if ((control & kSeSelfRelative) == 0) return false;
    out.control = control & (kSeDaclAutoInherited | kSeSaclAutoInherited |
                             kSeDaclProtected | kSeSaclProtected);
    const u32 owner = rd32(sd, 4), group = rd32(sd, 8), sacl = rd32(sd, 12), dacl = rd32(sd, 16);
    if (owner) {
        const usize n = sid_size(sd, owner);
        if (n == 0) return false;
        out.owner.assign(sd.begin() + owner, sd.begin() + owner + n);
    }
    if (group) {
        const usize n = sid_size(sd, group);
        if (n == 0) return false;
        out.group.assign(sd.begin() + group, sd.begin() + group + n);
    }
    if (control & kSeDaclPresent) {
        out.dacl_present = true;
        if (dacl == 0) out.dacl_null = true;
        else if (dacl >= sd.size() ||
                 !parse_acl(sd.subspan(dacl), out.dacl_revision, out.dacl)) return false;
    }
    if (control & kSeSaclPresent) {
        out.sacl_present = true;
        if (sacl == 0) out.sacl_null = true;
        else if (sacl >= sd.size() ||
                 !parse_acl(sd.subspan(sacl), out.sacl_revision, out.sacl)) return false;
    }
    return true;
}

std::vector<u8> build_sd(const Parts& parts, u32 info, bool kernel_object) {
    info = expand_info(info);
    std::vector<u8> sd(20, 0);
    sd[0] = 1;
    u16 control = kSeSelfRelative;
    auto append = [&](const std::vector<u8>& bytes, usize field) {
        while (sd.size() & 3u) sd.push_back(0);
        wr32(sd, field, static_cast<u32>(sd.size()));
        sd.insert(sd.end(), bytes.begin(), bytes.end());
    };
    if ((info & kOwner) && !parts.owner.empty()) append(parts.owner, 4);
    if ((info & kGroup) && !parts.group.empty()) append(parts.group, 8);
    if ((info & kSaclClasses) && parts.sacl_present) {
        std::vector<std::vector<u8>> selected;
        for (const auto& a : parts.sacl) {
            if (info & sacl_class_of(a[0])) selected.push_back(a);
        }
        // Only report a SACL when a selected class has ACEs, or the audit
        // SACL itself was asked for (advapi_acl_probe get_sacl: a file with
        // no SACL reports none).
        if (!selected.empty() || (info & kSacl) || kernel_object) {
            control |= kSeSaclPresent;
            control |= parts.control & (kSeSaclAutoInherited | kSeSaclProtected);
            if (!parts.sacl_null) append(build_acl(parts.sacl_revision, selected), 12);
        }
    }
    if ((info & kSaclClasses) && !parts.sacl_present && kernel_object) {
        control |= parts.control & kSeSaclAutoInherited;
    }
    if ((info & kDacl) && parts.dacl_present) {
        control |= kSeDaclPresent;
        control |= parts.control & (kSeDaclAutoInherited | kSeDaclProtected);
        if (!parts.dacl_null) append(build_acl(parts.dacl_revision, parts.dacl), 16);
    }
    sd[2] = static_cast<u8>(control);
    sd[3] = static_cast<u8>(control >> 8);
    return sd;
}

bool default_tree_sd(const std::string& raw_path, const Principal& who, Parts& out) {
    const std::string key = upper_ascii(normalize(raw_path));
    for (const auto& entry : default_entries()) {
        if (entry.path != key) continue;
        std::vector<u8> bytes;
        if (sddl::string_to_sd(substitute(entry.sddl, who), bytes) != 0) return false;
        return parse_sd(bytes, out);
    }
    return false;
}

namespace {

u32 effective_impl(capsule::Vfs& vfs, const std::string& path, const Principal& who,
                   Parts& out, bool& stored) {
    stored = false;
    if (const u32 e = load_parts(vfs, path, out, stored); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    if (stored) return error_codes::ERROR_SUCCESS;
    if (default_tree_sd(path, who, out)) return error_codes::ERROR_SUCCESS;
    const std::string parent = parent_of(path);
    if (parent.empty() || parent == path) {
        out = root_parts(who);
        return error_codes::ERROR_SUCCESS;
    }
    Parts p;
    bool parent_stored = false;
    if (const u32 e = effective_impl(vfs, parent, who, p, parent_stored);
        e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    out = created_under(p, is_directory(vfs, path), who);
    return error_codes::ERROR_SUCCESS;
}

/// Children in NTFS order: case-insensitive by name (the Tree* walk and
/// propagation visit them in this order, file_security_tree_walk_probe).
std::vector<capsule::DirectoryEntry> sorted_children(capsule::Vfs& vfs, const std::string& dir) {
    std::vector<capsule::DirectoryEntry> out;
    auto listing = vfs.list_dir(dir);
    if (listing.is_err()) return out;
    for (auto& entry : listing.value()) {
        if (entry.name == "." || entry.name == "..") continue;
        out.push_back(std::move(entry));
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return upper_ascii(a.name) < upper_ascii(b.name);
    });
    return out;
}

std::string child_path(const std::string& dir, const std::string& name) {
    return dir.back() == '\\' ? dir + name : dir + "\\" + name;
}

bool entry_is_dir(const capsule::DirectoryEntry& entry) {
    return (entry.info.attributes & capsule::FileAttributes::Directory) !=
           capsule::FileAttributes::None;
}

/// aclapi propagation below `dir` after its descriptor changed: stored
/// descriptors re-inherit; objects without one inherit on demand already,
/// but their descendants may have stored ones.
void propagate(capsule::Vfs& vfs, const std::string& dir, const Principal& who,
               usize& budget) {
    Parts parent;
    bool parent_stored = false;
    if (effective_impl(vfs, dir, who, parent, parent_stored) != error_codes::ERROR_SUCCESS) return;
    for (const auto& entry : sorted_children(vfs, dir)) {
        if (budget == 0) return;
        --budget;
        const std::string child = child_path(dir, entry.name);
        const bool child_dir = entry_is_dir(entry);
        Parts stored;
        bool found = false;
        if (load_parts(vfs, child, stored, found) == error_codes::ERROR_SUCCESS && found) {
            reinherit(stored, parent, child_dir);
            (void)store_parts(vfs, child, stored);
        }
        if (child_dir) propagate(vfs, child, who, budget);
    }
}

bool owner_assignable(const std::vector<u8>& owner, const Principal& who) {
    return owner == who.user || owner == who.owner || who.has_restore_privilege ||
           std::find(who.owner_groups.begin(), who.owner_groups.end(), owner) !=
               who.owner_groups.end();
}

bool has_audit_aces(const Parts& p) {
    for (const auto& a : p.sacl) {
        if (sacl_class_of(a[0]) == kSacl) return true;
    }
    return false;
}

} // namespace

void normalize_explicit(std::vector<std::vector<u8>>& aces, bool container) {
    std::vector<std::vector<u8>> out;
    for (auto& ace : aces) {
        if (!mask_bearing(ace[0]) || (ace[1] & INHERIT_ONLY_ACE) ||
            (rd32(ace, 4) & kGenericBits) == 0) {
            out.push_back(std::move(ace));
            continue;
        }
        const u8 inherit = ace[1] & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE);
        if (container && inherit != 0) {
            auto eff = ace;
            eff[1] = static_cast<u8>(ace[1] & ~(OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE |
                                                NO_PROPAGATE_INHERIT_ACE));
            wr32(eff, 4, map_file_generic(rd32(ace, 4)));
            auto io = ace;
            io[1] = static_cast<u8>(ace[1] | INHERIT_ONLY_ACE);
            out.push_back(std::move(eff));
            out.push_back(std::move(io));
        } else {
            wr32(ace, 4, map_file_generic(rd32(ace, 4)));
            out.push_back(std::move(ace));
        }
    }
    aces = std::move(out);
}

u32 effective_file_sd(capsule::Vfs& vfs, const std::string& raw_path,
                      const Principal& who, Parts& out) {
    bool stored = false;
    return effective_impl(vfs, full_path(vfs, raw_path), who, out, stored);
}

void materialize_file_sd(capsule::Vfs& vfs, const std::string& raw_path, const Principal& who) {
    const std::string path = full_path(vfs, raw_path);
    Parts cur;
    bool stored = false;
    if (effective_impl(vfs, path, who, cur, stored) != error_codes::ERROR_SUCCESS || stored) return;
    (void)store_parts(vfs, path, cur);
}

u32 check_new_file_sd(const Parts& supplied, const Principal& who) {
    if (!supplied.owner.empty() && !owner_assignable(supplied.owner, who)) {
        return 1307u; // ERROR_INVALID_OWNER (file_security_probe mk_sa_owner_ba, limited)
    }
    if (supplied.sacl_present && has_audit_aces(supplied) && !who.has_security_privilege) {
        return 1314u; // ERROR_PRIVILEGE_NOT_HELD
    }
    return error_codes::ERROR_SUCCESS;
}

u32 assign_new_file_sd(capsule::Vfs& vfs, const std::string& raw_path, bool is_directory,
                       const Parts* supplied, const Principal& who) {
    if (supplied == nullptr) return error_codes::ERROR_SUCCESS;
    const std::string path = full_path(vfs, raw_path);
    if (const u32 e = check_new_file_sd(*supplied, who); e != error_codes::ERROR_SUCCESS) return e;
    Parts parent;
    const std::string parent_path = parent_of(path);
    bool parent_stored = false;
    if (parent_path.empty()) {
        parent = root_parts(who);
    } else if (const u32 e = effective_impl(vfs, parent_path, who, parent, parent_stored);
               e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    // Start from what the object gets without a descriptor, then apply the
    // supplied components (file_security_probe sa_*):
    //  - owner / group replace the token's (and CREATOR OWNER / GROUP ACEs
    //    then name them: sa_osy, sa_gwd);
    //  - a DACL replaces the inherited one, generic rights mapped, and is
    //    stored protected whatever its control says (sa_dacl, sa_aidacl:
    //    0x9004); a NULL DACL stays NULL and unprotected (sa_null: 0x8004);
    //  - a SACL is taken as given.
    Principal creator = who;
    if (!supplied->owner.empty()) creator.owner = supplied->owner;
    if (!supplied->group.empty()) creator.primary_group = supplied->group;
    Parts out = created_under(parent, is_directory, creator);
    if (supplied->dacl_present) {
        out.dacl_present = true;
        out.dacl_null = supplied->dacl_null;
        out.dacl_revision = supplied->dacl_revision;
        out.dacl = supplied->dacl;
        normalize_explicit(out.dacl, is_directory);
        out.control = static_cast<u16>(out.control & ~kSeDaclAutoInherited);
        if (!out.dacl_null) out.control |= kSeDaclProtected;
    }
    if (supplied->sacl_present) {
        out.sacl_present = true;
        out.sacl_null = supplied->sacl_null;
        out.sacl_revision = supplied->sacl_revision;
        out.sacl = supplied->sacl;
    }
    return store_parts(vfs, path, out);
}

u32 set_object_file_sd(capsule::Vfs& vfs, const std::string& raw_path, u32 info,
                       const Parts& in, const Principal& who) {
    const std::string path = full_path(vfs, raw_path);
    info = expand_info(info);
    Parts cur;
    bool stored = false;
    if (const u32 e = effective_impl(vfs, path, who, cur, stored); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    if ((info & kOwner) && !in.owner.empty() && !owner_assignable(in.owner, who)) {
        return 1307u; // ERROR_INVALID_OWNER (sfs_owner_sy / nts_owner_sy, limited)
    }
    const bool dir = is_directory(vfs, path);
    // Nothing propagates: children that inherit on demand keep what they
    // have now.
    if (dir && (info & (kDacl | kSacl))) {
        for (const auto& entry : sorted_children(vfs, path)) {
            materialize_file_sd(vfs, child_path(path, entry.name), who);
        }
    }
    if ((info & kOwner) && !in.owner.empty()) cur.owner = in.owner;
    if ((info & kGroup) && !in.group.empty()) cur.group = in.group;
    if (info & kDacl) {
        // Stored as given and protected; SE_DACL_AUTO_INHERITED cleared,
        // whatever the caller's control or the PROTECTED/UNPROTECTED bits
        // (file_security_probe sfs_df_ai, sfs_df_ar, sfs_df_unprot,
        // nts_dacl_ai: all read back 0x9004 with exactly the given ACEs).
        cur.dacl_present = true;
        cur.dacl_null = in.dacl_null;
        cur.dacl_revision = in.dacl_revision;
        cur.dacl = in.dacl;
        normalize_explicit(cur.dacl, dir);
        cur.control = static_cast<u16>(cur.control & ~kSeDaclAutoInherited);
        if (!cur.dacl_null) cur.control |= kSeDaclProtected;
        else cur.control = static_cast<u16>(cur.control & ~kSeDaclProtected);
    }
    if (info & kSaclClasses) {
        std::vector<std::vector<u8>> keep;
        for (const auto& a : cur.sacl) {
            if ((info & sacl_class_of(a[0])) == 0) keep.push_back(a);
        }
        for (const auto& a : in.sacl) {
            if (info & sacl_class_of(a[0])) keep.push_back(a);
        }
        cur.sacl = std::move(keep);
        cur.sacl_present = true;
        if (info & kSacl) cur.sacl_null = in.sacl_null && cur.sacl.empty();
    }
    return store_parts(vfs, path, cur);
}

u32 merge_components(Parts& cur, u32 info, const Parts& in, const Principal& who) {

    info = expand_info(info);
    if (info & kOwner) {
        if (in.owner.empty()) return error_codes::ERROR_INVALID_PARAMETER;
        const bool allowed =
            in.owner == who.user || who.has_restore_privilege ||
            std::find(who.owner_groups.begin(), who.owner_groups.end(), in.owner) !=
                who.owner_groups.end();
        if (!allowed) return 1307u; // ERROR_INVALID_OWNER
    }
    if ((info & kSacl) && !who.has_security_privilege) {
        return 1314u; // ERROR_PRIVILEGE_NOT_HELD
    }
    if (info & kOwner) cur.owner = in.owner;
    if (info & kGroup) cur.group = in.group;
    if (info & kDacl) {
        cur.dacl_present = true;
        cur.dacl_null = in.dacl_null;
        cur.dacl_revision = in.dacl_revision;
        cur.dacl = in.dacl;
        cur.control |= kSeDaclAutoInherited;
        // A NULL DACL is stored protected: SetNamedSecurityInfoW(DACL, NULL)
        // reads back control 0x9404 with no DACL
        // (advapi_named_null_dacl_probe after_null_named_dacl, x86 = x64).
        if ((info & kProtectedDacl) || (in.dacl_null && !(info & kUnprotectedDacl))) {
            cur.control |= kSeDaclProtected;
        } else if (info & kUnprotectedDacl) {
            cur.control &= ~kSeDaclProtected;
        }
    }
    if (info & kSaclClasses) {
        std::vector<std::vector<u8>> keep;
        for (const auto& a : cur.sacl) {
            if ((info & sacl_class_of(a[0])) == 0) keep.push_back(a);
        }
        for (const auto& a : in.sacl) {
            if (info & sacl_class_of(a[0])) keep.push_back(a);
        }
        cur.sacl = std::move(keep);
        cur.sacl_present = true;
        cur.sacl_null = (info & kSacl) ? in.sacl_null : cur.sacl_null && cur.sacl.empty();
        if (info & kSacl) {
            cur.control |= kSeSaclAutoInherited;
            if (info & kProtectedSacl) cur.control |= kSeSaclProtected;
            else if (info & kUnprotectedSacl) cur.control &= ~kSeSaclProtected;
        }
    }
    return error_codes::ERROR_SUCCESS;
}

namespace {

/// SetNamedSecurityInfo / SetSecurityInfo on a file object itself: merge
/// the selected components, map generic rights of the explicit ACEs, and
/// re-inherit from the parent unless protected.
u32 apply_named(capsule::Vfs& vfs, const std::string& path, u32 info, const Parts& raw_in,
                const Principal& who, bool& dir) {
    Parts cur;
    bool stored = false;
    if (const u32 e = effective_impl(vfs, path, who, cur, stored); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    dir = is_directory(vfs, path);
    Parts in = raw_in;
    normalize_explicit(in.dacl, dir);
    if (const u32 e = merge_components(cur, info, in, who); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    // A DACL set without PROTECTED_DACL_SECURITY_INFORMATION is
    // unprotected, whatever the object had (file_security_probe named_d_d:
    // a SetFileSecurity-protected 0x9004 directory reads back 0x8404 with its
    // inherited ACEs). A NULL DACL stays protected (merge_components).
    if ((info & kDacl) && !(info & kProtectedDacl) && !in.dacl_null) {
        cur.control = static_cast<u16>(cur.control & ~kSeDaclProtected);
    }
    if (info & (kDacl | kSacl)) {
        const std::string parent = parent_of(path);
        if (!parent.empty() && parent != path) {
            Parts p;
            bool parent_stored = false;
            if (effective_impl(vfs, parent, who, p, parent_stored) == error_codes::ERROR_SUCCESS) {
                Parts before = cur;
                reinherit(cur, p, dir);
                if (!(info & kDacl)) {
                    cur.dacl = before.dacl;
                    cur.control = static_cast<u16>(
                        (cur.control & ~kSeDaclAutoInherited) |
                        (before.control & kSeDaclAutoInherited));
                }
                if (!(info & kSacl)) { cur.sacl = before.sacl; }
            }
        }
    }
    return store_parts(vfs, path, cur);
}

u32 set_file_sd_no_propagate(capsule::Vfs& vfs, const std::string& path, u32 info,
                             const Parts& in, const Principal& who) {
    bool dir = false;
    return apply_named(vfs, path, info, in, who, dir);
}

} // namespace

u32 set_file_sd(capsule::Vfs& vfs, const std::string& raw_path, u32 info,
                const Parts& in, const Principal& who) {
    const std::string path = full_path(vfs, raw_path);
    info = expand_info(info);
    bool dir = false;
    if (const u32 e = apply_named(vfs, path, info, in, who, dir); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    // Learn: inheritable ACEs are propagated to existing child objects
    // (file_security_probe named_d_*, ssi_ddf_r).
    if (dir && (info & (kDacl | kSacl))) {
        usize budget = 200000;
        propagate(vfs, path, who, budget);
    }
    return error_codes::ERROR_SUCCESS;
}

namespace {

struct TreeWalk {
    capsule::Vfs& vfs;
    const Principal& who;
    u32 info;
    const Parts& in;
    bool keep_explicit;
    u32 invoke;            // PROG_INVOKE_SETTING
    TreeProgress progress;
    void* ctx;
    bool cancelled{false};
    std::string root;
};

constexpr u32 kProgressInvokeNever = 1;
constexpr u32 kProgressInvokeEveryObject = 2;
constexpr u32 kProgressInvokeOnError = 3;
constexpr u32 kProgressCancelOperation = 4;
constexpr u32 kProgressInvokePrePostError = 6;

/// Report one event; false when the callback cancelled the operation.
bool report(TreeWalk& w, const std::string& name, u32 status, bool set) {
    if (w.progress == nullptr) return true;
    const bool every = w.invoke == kProgressInvokeEveryObject ||
                       w.invoke == kProgressInvokePrePostError;
    const bool on_error = w.invoke == kProgressInvokeOnError && status != 0;
    if (!every && !on_error) return true;
    w.invoke = w.progress(w.ctx, name, status, w.invoke, set);
    if (w.invoke == kProgressCancelOperation) {
        w.cancelled = true;
        return false;
    }
    return true;
}

/// Reset one object below the root: owner/group when selected, protection
/// and (unless kept) explicit ACEs dropped, then re-inherit from `parent`.
u32 reset_child(TreeWalk& w, const std::string& path, bool dir, const Parts& parent) {
    Parts cur;
    bool stored = false;
    if (const u32 e = effective_impl(w.vfs, path, w.who, cur, stored);
        e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    if ((w.info & kOwner) && !w.in.owner.empty()) cur.owner = w.in.owner;
    if ((w.info & kGroup) && !w.in.group.empty()) cur.group = w.in.group;
    if (w.info & kDacl) {
        cur.control = static_cast<u16>(cur.control & ~kSeDaclProtected);
        if (cur.dacl_null) {
            cur.dacl_null = false;
            cur.dacl.clear();
        }
        cur.dacl_present = true;
        cur.dacl = w.keep_explicit ? explicit_only(cur.dacl) : std::vector<std::vector<u8>>{};
    }
    if (w.info & kSacl) {
        cur.control = static_cast<u16>(cur.control & ~kSeSaclProtected);
        std::vector<std::vector<u8>> keep;
        for (const auto& a : cur.sacl) {
            if (sacl_class_of(a[0]) != kSacl ||
                (w.keep_explicit && (a[1] & INHERITED_ACE) == 0)) {
                keep.push_back(a);
            }
        }
        cur.sacl = std::move(keep);
        if (w.info & kSacl) cur.control |= kSeSaclAutoInherited;
    }
    Parts before = cur;
    reinherit(cur, parent, dir);
    if (!(w.info & kDacl)) {
        cur.dacl = before.dacl;
        cur.control = static_cast<u16>((cur.control & ~kSeDaclAutoInherited) |
                                       (before.control & kSeDaclAutoInherited));
    }
    if (!(w.info & kSacl)) cur.sacl = before.sacl;
    return store_parts(w.vfs, path, cur);
}

/// Depth-first walk in NTFS order. An object reached from its previous
/// sibling gets a "pre" event (set = FALSE); the first child of a directory
/// does not; every object gets a "post" event once it is set, a directory
/// after its children (file_security_tree_walk_probe inv=2).
u32 walk_children(TreeWalk& w, const std::string& dir) {
    Parts parent;
    bool parent_stored = false;
    if (const u32 e = effective_impl(w.vfs, dir, w.who, parent, parent_stored);
        e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    bool first = true;
    for (const auto& entry : sorted_children(w.vfs, dir)) {
        const std::string child = child_path(dir, entry.name);
        const bool child_dir = entry_is_dir(entry);
        if (!first && !report(w, child, 0, false)) return 5u;
        first = false;
        u32 status = reset_child(w, child, child_dir, parent);
        if (status == error_codes::ERROR_SUCCESS && child_dir) {
            if (const u32 e = walk_children(w, child); e != error_codes::ERROR_SUCCESS) {
                if (w.cancelled) return e;
                status = e;
            }
            // The directory's own descriptor was set before its children
            // re-inherited from it; Windows reports it after them.
        }
        if (!report(w, child, status, status == 0)) return 5u;
    }
    return error_codes::ERROR_SUCCESS;
}

} // namespace

u32 tree_apply_file_sd(capsule::Vfs& vfs, const std::string& raw_root, u32 info,
                       const Parts& in, bool keep_explicit, const Principal& who,
                       u32 invoke_setting, TreeProgress progress, void* progress_ctx) {
    const std::string root = full_path(vfs, raw_root);
    info = expand_info(info);
    // ProgressCancelOperation as the starting setting cancels before
    // anything is touched (file_security_tree_walk_probe inv=4 -> 5).
    if (invoke_setting == kProgressCancelOperation) return 5u;
    if ((info & kDacl) && in.dacl_null) return 1336u; // ERROR_INVALID_ACL (reset_null)
    if ((info & 0x0001FFFFu) == 0) return error_codes::ERROR_SUCCESS; // si_zero
    if (const u32 e = set_file_sd_no_propagate(vfs, root, info, in, who);
        e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    TreeWalk w{vfs, who, info, in, keep_explicit, invoke_setting, progress, progress_ctx};
    w.root = root;
    if (is_directory(vfs, root)) {
        if (const u32 e = walk_children(w, root); e != error_codes::ERROR_SUCCESS) return e;
    }
    if (!report(w, root, 0, true)) return 5u;
    return error_codes::ERROR_SUCCESS;
}

u32 effective_rights(const std::vector<std::vector<u8>>& aces,
                     std::span<const u8> trustee,
                     const std::vector<std::vector<u8>>& aliases) {
    const auto everyone = encode_sid(1, {0});
    auto applies = [&](const std::vector<u8>& sid) {
        if (sid.size() == trustee.size() &&
            std::equal(sid.begin(), sid.end(), trustee.begin())) return true;
        if (sid == everyone) return true;
        return std::find(aliases.begin(), aliases.end(), sid) != aliases.end();
    };
    u32 allowed = 0, denied = 0;
    for (const auto& ace : aces) {
        if (ace[1] & INHERIT_ONLY_ACE) continue;
        if (ace[0] != ACCESS_ALLOWED_ACE_TYPE && ace[0] != ACCESS_DENIED_ACE_TYPE) continue;
        if (!applies(ace_sid(ace))) continue;
        const u32 mask = rd32(ace, 4);
        if (ace[0] == ACCESS_DENIED_ACE_TYPE) denied |= mask & ~allowed;
        else allowed |= mask & ~denied;
    }
    return allowed;
}

} // namespace vitreo::winapi::named_sd
