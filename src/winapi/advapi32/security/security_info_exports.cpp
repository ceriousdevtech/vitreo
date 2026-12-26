// SPDX-License-Identifier: LGPL-2.1-only

/// @file security_info_exports.cpp
/// @brief advapi32 descriptor accessors and named security info:
/// GetSecurityDescriptorDacl/Owner/Control, GetNamedSecurityInfoW and
/// SetNamedSecurityInfoW, plus the owner/group reader shared with
/// GetSecurityDescriptorGroup (token_operations_exports.cpp).
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/registry_key_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <cstdio>
#include <cstring>
#include <optional>
#include <utility>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

// Microsoft Learn (securitybaseapi!GetSecurityDescriptorOwner /
// GetSecurityDescriptorGroup): return a pointer into the descriptor's
// owner/group SID. Self-relative SDs store offsets at +4/+8; absolute
// SDs store pointers at +4/+8 (x86) or +8/+16 (x64). A missing SID
// writes NULL and does not touch *lpb*Defaulted.
void get_descriptor_principal(Marshaler& m, bool owner) {
    constexpr u16 SE_OWNER_DEFAULTED = 0x0001;
    constexpr u16 SE_GROUP_DEFAULTED = 0x0002;
    constexpr u16 SE_SELF_RELATIVE = 0x8000;

    const GuestAddr descriptor = m.arg_ptr(0);
    const GuestAddr p_sid = m.arg_ptr(1);
    const GuestAddr p_def = m.arg_ptr(2);
    if (descriptor == 0 || p_sid == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto revision = m.read_u8(descriptor);
    const auto control_result = m.read_u16(descriptor + 2);
    if (revision.is_err() || control_result.is_err() ||
        revision.value() != 1) {
        set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);
        m.set_return(0);
        return;
    }

    const u16 control = control_result.value();
    GuestAddr sid = 0;
    if ((control & SE_SELF_RELATIVE) != 0) {
        const u32 field = owner ? 4u : 8u;
        const u32 offset = m.read_u32(descriptor + field).value_or(0);
        if (offset != 0) {
            sid = descriptor + offset;
        }
    } else {
        const u32 pointer_base = m.cpu_is_64bit() ? 8u : 4u;
        const u32 pointer_size = m.cpu_is_64bit() ? 8u : 4u;
        const u32 pointer_index = owner ? 0u : 1u;
        sid = m.read_ptr(
                      descriptor + pointer_base +
                      pointer_index * pointer_size)
                  .value_or(0);
    }

    if (m.write_ptr(p_sid, sid).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    if (sid != 0 && p_def != 0) {
        const u16 bit = owner ? SE_OWNER_DEFAULTED : SE_GROUP_DEFAULTED;
        (void)m.write_u32(p_def, (control & bit) != 0 ? 1u : 0u);
    }
    m.set_return(1);
}

/// Registers GetSecurityDescriptorDacl/Owner/Control, GetNamedSecurityInfoW,
/// SetNamedSecurityInfoW.
namespace {

/// The physical key a registry object name ("MACHINE\\SOFTWARE\\X",
/// "CURRENT_USER\\...", "CLASSES_ROOT\\...", "USERS\\...", or an
/// "HKEY_..." root name) names in the view SE_REGISTRY_WOW64_32KEY /
/// _64KEY select; nullopt when no registry is attached or the key is absent.
std::optional<capsule::Registry::KeyPath> named_registry_path(SecurityStubs& stubs,
                                                              const std::string& name,
                                                              u32 object_type) {
    RegistryThunks* registry = stubs.registry();
    if (registry == nullptr || stubs.key_security() == nullptr) return std::nullopt;
    std::string upper = normalize_registry_object_name(name);
    if (upper.rfind("HKEY_", 0) == 0) upper.erase(0, 5);
    static constexpr std::pair<const char*, u32> kRoots[] = {
        {"LOCAL_MACHINE", 0x80000002u}, {"MACHINE", 0x80000002u}, {"CURRENT_USER", 0x80000001u},
        {"CLASSES_ROOT", 0x80000000u}, {"USERS", 0x80000003u}};
    for (const auto& [root_name, root] : kRoots) {
        const std::string prefix = root_name;
        if (upper != prefix && upper.rfind(prefix + "\\", 0) != 0) continue;
        // The subkey: what follows the root name (and an "HKEY_" prefix) and
        // its separator.
        usize skip = (name.size() >= 5 && normalize_registry_object_name(name.substr(0, 5)) == "HKEY_" ? 5 : 0) +
                     prefix.size();
        if (skip < name.size()) ++skip;
        std::wstring subkey;
        for (usize i = skip; i < name.size(); ++i) {
            subkey.push_back(name[i] == '/' ? L'\\' : static_cast<wchar_t>(static_cast<unsigned char>(name[i])));
        }
        const capsule::RegView view = object_type == 12 ? capsule::RegView::Wow32
                                    : object_type == 13 ? capsule::RegView::Native64
                                                        : capsule::RegView::Default;
        return registry->physical_key_path(root, subkey, view);
    }
    return std::nullopt;
}

} // namespace

namespace {

/// What GetNamedSecurityInfoW / SetNamedSecurityInfoW reach: the security
/// stubs (they outlive the registry) and the capsule VFS pointer the
/// registration received (held by value).
struct SecurityInfoCtx {
    SecurityStubs& stubs;
    capsule::Vfs* vfs;
};

// BOOL GetSecurityDescriptorDacl(PSD, LPBOOL, PACL*, LPBOOL)
void advapi32_GetSecurityDescriptorDacl(Marshaler& m) {
    constexpr u16 SE_DACL_PRESENT = 0x0004;
    constexpr u16 SE_DACL_DEFAULTED = 0x0008;
    constexpr u16 SE_SELF_RELATIVE = 0x8000;

    const GuestAddr descriptor = m.arg_ptr(0);
    GuestAddr p_present = m.arg_ptr(1);
    GuestAddr p_dacl    = m.arg_ptr(2);
    GuestAddr p_def     = m.arg_ptr(3);
    if (descriptor == 0 || p_present == 0 || p_dacl == 0 ||
        p_def == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    auto control_result = m.read_u16(descriptor + 2);
    if (control_result.is_err()) {
        set_last_error(error_codes::ERROR_INVALID_DATA);
        m.set_return(0);
        return;
    }
    const u16 control = control_result.value();
    const bool present = (control & SE_DACL_PRESENT) != 0;
    GuestAddr dacl = 0;
    if (present) {
        if ((control & SE_SELF_RELATIVE) != 0) {
            auto offset = m.read_u32(descriptor + 16);
            if (offset.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_DATA);
                m.set_return(0);
                return;
            }
            if (offset.value() != 0) {
                dacl = descriptor + offset.value();
            }
        } else {
            auto pointer = m.read_ptr(
                descriptor + (m.cpu_is_64bit() ? 32u : 16u));
            if (pointer.is_err()) {
                set_last_error(error_codes::ERROR_INVALID_DATA);
                m.set_return(0);
                return;
            }
            dacl = pointer.value();
        }
    }
    (void)m.write_u32(p_present, present ? 1u : 0u);
    if (present) (void)m.write_ptr(p_dacl, dacl);
    // *lpbDaclDefaulted is written either way (advapi_sdapi_probe
    // gsdd_after_false: not present, def 0x55 -> 0).
    (void)m.write_u32(p_def, (control & SE_DACL_DEFAULTED) != 0 ? 1u : 0u);
    m.set_return(1);
}

// BOOL GetSecurityDescriptorOwner(PSD, PSID*, LPBOOL)
// Microsoft Learn (securitybaseapi!GetSecurityDescriptorOwner).
void advapi32_GetSecurityDescriptorOwner(Marshaler& m) {
    get_descriptor_principal(m, true);
}

// BOOL GetSecurityDescriptorControl(PSD, PSECURITY_DESCRIPTOR_CONTROL, LPDWORD)
void advapi32_GetSecurityDescriptorControl(Marshaler& m) {
    const GuestAddr descriptor = m.arg_ptr(0);
    const GuestAddr control_out = m.arg_ptr(1);
    const GuestAddr revision_out = m.arg_ptr(2);
    if (descriptor == 0 || control_out == 0 || revision_out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto revision = m.read_u8(descriptor);
    const auto control = m.read_u16(descriptor + 2);
    if (revision.is_err() || control.is_err() ||
        revision.value() != 1) {
        set_last_error(error_codes::ERROR_INVALID_SECURITY_DESCR);
        m.set_return(0);
        return;
    }
    if (m.write_u16(control_out, control.value()).is_err() ||
        m.write_u32(revision_out, revision.value()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    VITREO_TRACE(
        "[advapi32] GetSecurityDescriptorControl(sd=0x%llx) "
        "-> TRUE control=0x%04x revision=%u\n",
        static_cast<unsigned long long>(descriptor),
        control.value(), revision.value());
    m.set_return(1);
}

/// The object name of a *NamedSecurityInfo call: UTF-16, or CP_ACP for
/// the A forms.
std::optional<std::string> read_object_name(Marshaler& m, GuestAddr name, bool wide) {
    auto r = wide ? m.read_wide_string(name) : m.read_ansi_string(name);
    if (r.is_err()) return std::nullopt;
    return wide ? r.value() : capsule::ansi_to_utf8(r.value());
}

// DWORD GetNamedSecurityInfoW(LPCWSTR, SE_OBJECT_TYPE, SI, PSID*, PSID*,
//                             PACL*, PACL*, PSECURITY_DESCRIPTOR*)
// Microsoft Learn (aclapi!GetNamedSecurityInfoW): ERROR_SUCCESS + LocalFree
// buffer in *ppSecurityDescriptor; optional SID/ACL outs point into that SD.
void get_named_security_info(Marshaler& m, SecurityInfoCtx& c, bool wide) {
    SecurityStubs& stubs = c.stubs;
    capsule::Vfs* const vfs = c.vfs;
    constexpr u32 SE_FILE_OBJECT = 1;
    constexpr u32 SE_REGISTRY_KEY = 4;
    constexpr u32 SE_REGISTRY_WOW64_32KEY = 12;
    constexpr u32 SE_REGISTRY_WOW64_64KEY = 13;

    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 object_type = static_cast<u32>(m.arg(1));
    const u32 security_info = named_sd::expand_info(static_cast<u32>(m.arg(2)));
    const GuestAddr owner_out = m.arg_ptr(3);
    const GuestAddr group_out = m.arg_ptr(4);
    const GuestAddr dacl_out = m.arg_ptr(5);
    const GuestAddr sacl_out = m.arg_ptr(6);
    const GuestAddr descriptor_out = m.arg_ptr(7);

    if (name_ptr == 0 || (security_info & 0x0001FFFFu) == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    // Learn: ppSecurityDescriptor is required if any SID/ACL out is.
    if (descriptor_out == 0 &&
        (owner_out || group_out || dacl_out || sacl_out)) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const bool is_registry =
        object_type == SE_REGISTRY_KEY ||
        object_type == SE_REGISTRY_WOW64_32KEY ||
        object_type == SE_REGISTRY_WOW64_64KEY;
    if (object_type != SE_FILE_OBJECT && !is_registry) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED advapi32!GetNamedSecurityInfoW: "
                "SE_OBJECT_TYPE %u (no per-object descriptor store)\n",
                object_type);
        }
        m.set_return(error_codes::ERROR_NOT_SUPPORTED);
        return;
    }
    auto path_result = read_object_name(m, name_ptr, wide);
    if (!path_result.has_value()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    const std::string& path = *path_result;
    const named_sd::Principal who = stubs.principal();
    // Reading the audit SACL needs SE_SECURITY_NAME held (aclapi
    // enables it itself when present).
    if ((security_info & named_sd::kSacl) != 0 && !who.has_security_privilege) {
        m.set_return(1314u /*ERROR_PRIVILEGE_NOT_HELD*/);
        return;
    }

    named_sd::Parts parts;
    if (is_registry) {
        if (!is_registry_object_name(path)) {
            m.set_return(error_codes::ERROR_INVALID_NAME);
            return;
        }
        const auto key = named_registry_path(stubs, path, object_type);
        if (!key.has_value()) {
            m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
            return;
        }
        if (const u32 e = stubs.key_security()->check_by_name(*key, security_info, false);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
        if (!stubs.key_security()->effective(*key, parts)) {
            m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
            return;
        }
    } else {
        if (vfs == nullptr) {
            m.set_return(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            return;
        }
        if (vfs->stat(path).is_err()) {
            m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
            return;
        }
        if (const u32 e = named_sd::effective_file_sd(*vfs, path, who, parts);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
    }

    // The returned copy holds exactly the requested components.
    const std::vector<u8> descriptor = named_sd::build_sd(parts, security_info);
    if (descriptor_out == 0) {
        m.set_return(error_codes::ERROR_SUCCESS);
        return;
    }
    const GuestAddr allocated =
        stubs.alloc_local_memory(static_cast<u32>(descriptor.size()));
    if (allocated == 0) {
        m.set_return(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return;
    }
    if (m.memory().write_bytes(allocated, descriptor.data(),
                               descriptor.size()).is_err()) {
        stubs.free_local_memory(allocated);
        m.set_return(error_codes::ERROR_NOACCESS);
        return;
    }
    const u32 owner_off = sd_u32_at(descriptor, 4);
    const u32 group_off = sd_u32_at(descriptor, 8);
    const u32 sacl_off = sd_u32_at(descriptor, 12);
    const u32 dacl_off = sd_u32_at(descriptor, 16);
    // Outs for components that were not requested are left untouched
    // (advapi_acl_probe get_dacl_only: o=1 g=1 s=1).
    if (owner_out && (security_info & named_sd::kOwner)) {
        (void)m.write_ptr(owner_out, owner_off ? allocated + owner_off : 0);
    }
    if (group_out && (security_info & named_sd::kGroup)) {
        (void)m.write_ptr(group_out, group_off ? allocated + group_off : 0);
    }
    if (dacl_out && (security_info & named_sd::kDacl)) {
        (void)m.write_ptr(dacl_out, dacl_off ? allocated + dacl_off : 0);
    }
    if (sacl_out && (security_info & named_sd::kSaclClasses)) {
        (void)m.write_ptr(sacl_out, sacl_off ? allocated + sacl_off : 0);
    }
    (void)m.write_ptr(descriptor_out, allocated);
    m.set_return(error_codes::ERROR_SUCCESS);
}

// DWORD SetNamedSecurityInfoW(LPWSTR, SE_OBJECT_TYPE,
//     SECURITY_INFORMATION, PSID, PSID, PACL, PACL)
// Only the components named in SecurityInfo change (advapi_acl_probe).
void set_named_security_info(Marshaler& m, SecurityInfoCtx& c, bool wide) {
    SecurityStubs& stubs = c.stubs;
    capsule::Vfs* const vfs = c.vfs;
    constexpr u32 SE_FILE_OBJECT = 1;
    constexpr u32 SE_REGISTRY_KEY = 4;
    constexpr u32 SE_REGISTRY_WOW64_32KEY = 12;
    constexpr u32 SE_REGISTRY_WOW64_64KEY = 13;

    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 object_type = static_cast<u32>(m.arg(1));
    const u32 information = named_sd::expand_info(static_cast<u32>(m.arg(2)));
    const GuestAddr owner = m.arg_ptr(3);
    const GuestAddr group = m.arg_ptr(4);
    const GuestAddr dacl = m.arg_ptr(5);
    const GuestAddr sacl = m.arg_ptr(6);

    if (name_ptr == 0 || (information & 0x0001FFFFu) == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    const bool is_registry =
        object_type == SE_REGISTRY_KEY ||
        object_type == SE_REGISTRY_WOW64_32KEY ||
        object_type == SE_REGISTRY_WOW64_64KEY;
    if (object_type != SE_FILE_OBJECT && !is_registry) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::fprintf(stderr,
                "[vitreo] UNIMPLEMENTED advapi32!SetNamedSecurityInfoW: "
                "SE_OBJECT_TYPE %u (no per-object descriptor store)\n",
                object_type);
        }
        m.set_return(error_codes::ERROR_NOT_SUPPORTED);
        return;
    }
    auto path_result = read_object_name(m, name_ptr, wide);
    if (!path_result.has_value()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    const std::string& path = *path_result;

    auto read_sid = [&m](GuestAddr sid, std::vector<u8>& bytes) -> bool {
        if (sid == 0) return true;
        if (SecurityStubs::is_valid_sid(m, sid) == 0) return false;
        const usize size = 8 + static_cast<usize>(m.read_u8(sid + 1).value_or(0)) * 4;
        bytes.resize(size);
        return m.memory().read_bytes(sid, bytes.data(), size).is_ok();
    };
    // aclapi reads the ACL header loosely (file_security_acl_header_probe):
    // WiX Burn's per-user ResetPathPermissions passes an all-zero ACL and
    // Windows takes it as an empty one.
    auto read_acl = [&m](GuestAddr acl, bool& is_null, u8& revision,
                         std::vector<std::vector<u8>>& aces) -> u32 {
        is_null = acl == 0;
        if (acl == 0) return error_codes::ERROR_SUCCESS;
        return file_security::read_aclapi_acl(m, acl, revision, aces);
    };
    named_sd::Parts in;
    if (((information & named_sd::kOwner) && !read_sid(owner, in.owner)) ||
        ((information & named_sd::kGroup) && !read_sid(group, in.group))) {
        m.set_return(error_codes::ERROR_INVALID_DATA);
        return;
    }
    if (information & named_sd::kDacl) {
        if (const u32 e = read_acl(dacl, in.dacl_null, in.dacl_revision, in.dacl);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
    }
    if (information & named_sd::kSaclClasses) {
        if (const u32 e = read_acl(sacl, in.sacl_null, in.sacl_revision, in.sacl);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
    }
    const named_sd::Principal who = stubs.principal();

    if (is_registry) {
        if (!is_registry_object_name(path)) {
            m.set_return(error_codes::ERROR_INVALID_NAME);
            return;
        }
        const auto key = named_registry_path(stubs, path, object_type);
        if (!key.has_value()) {
            m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
            return;
        }
        // aclapi: merge, re-inherit, propagate (registry_key_security.hpp).
        m.set_return(stubs.key_security()->set_aclapi(*key, information, in));
        return;
    }
    if (vfs == nullptr) {
        m.set_return(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return;
    }
    if (vfs->stat(path).is_err()) {
        m.set_return(error_codes::ERROR_FILE_NOT_FOUND);
        return;
    }
    const u32 e = named_sd::set_file_sd(*vfs, path, information, in, who);
    VITREO_TRACE("[advapi32] SetNamedSecurityInfoW(\"%s\", info=0x%x) -> %u\n",
                 path.c_str(), information, e);
    m.set_return(e);
}

void advapi32_GetNamedSecurityInfoW(Marshaler& m, SecurityInfoCtx& c) { get_named_security_info(m, c, true); }
void advapi32_GetNamedSecurityInfoA(Marshaler& m, SecurityInfoCtx& c) { get_named_security_info(m, c, false); }
void advapi32_SetNamedSecurityInfoW(Marshaler& m, SecurityInfoCtx& c) { set_named_security_info(m, c, true); }
void advapi32_SetNamedSecurityInfoA(Marshaler& m, SecurityInfoCtx& c) { set_named_security_info(m, c, false); }

/// Guest state one Tree* call's progress events need.
struct TreeCallbackCtx {
    Marshaler& m;
    SecurityStubs& stubs;
    GuestAddr fn;
    GuestAddr args;
    bool wide;
};

/// FN_PROGRESS(pObjectName, Status, pInvokeSetting, Args, SecuritySet).
/// The name and the PROG_INVOKE_SETTING live in a scratch block the call
/// owns; SecuritySet arrives as a BOOL value (file_security_tree_walk_probe:
/// dereferencing it as Learn's BOOL* faults).
u32 tree_progress(void* raw, const std::string& name, u32 status, u32 invoke, bool set) {
    auto& t = *static_cast<TreeCallbackCtx*>(raw);
    if (t.fn == 0 || !t.stubs.guest_call()) return invoke;
    std::vector<u8> text;
    if (t.wide) {
        std::u16string w;   // UTF-8 -> UTF-16
        for (usize i = 0; i < name.size();) {
            u32 cp = static_cast<unsigned char>(name[i]);
            usize n = 1;
            if (cp >= 0xF0 && i + 3 < name.size()) { cp = ((cp & 7u) << 18) | ((name[i+1] & 0x3Fu) << 12) | ((name[i+2] & 0x3Fu) << 6) | (name[i+3] & 0x3Fu); n = 4; }
            else if (cp >= 0xE0 && i + 2 < name.size()) { cp = ((cp & 0xFu) << 12) | ((name[i+1] & 0x3Fu) << 6) | (name[i+2] & 0x3Fu); n = 3; }
            else if (cp >= 0xC0 && i + 1 < name.size()) { cp = ((cp & 0x1Fu) << 6) | (name[i+1] & 0x3Fu); n = 2; }
            i += n;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                w.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
                w.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
            } else {
                w.push_back(static_cast<char16_t>(cp));
            }
        }
        w.push_back(0);
        text.resize(w.size() * 2);
        std::memcpy(text.data(), w.data(), text.size());
    } else {
        text.assign(name.begin(), name.end());
        text.push_back(0);
    }
    const u32 size = static_cast<u32>(text.size() + 8);
    const GuestAddr block = t.stubs.alloc_local_memory(size);
    if (block == 0) return invoke;
    const GuestAddr setting = block;
    const GuestAddr name_at = block + 8;
    (void)t.m.write_u32(setting, invoke);
    (void)t.m.memory().write_bytes(name_at, text.data(), text.size());
    const u64 args[5] = {name_at, status, setting, t.args, set ? 1u : 0u};
    (void)t.stubs.guest_call()(t.fn, args, 5, t.m.cpu_is_64bit());
    const u32 next = t.m.read_u32(setting).value_or(invoke);
    t.stubs.free_local_memory(block);
    return next;
}

/// TreeResetNamedSecurityInfo{W,A}(pObjectName, ObjectType, SecurityInfo,
///   pOwner, pGroup, pDacl, pSacl, KeepExplicit, fnProgress,
///   ProgressInvokeSetting, Args) and TreeSetNamedSecurityInfo{W,A}(...,
///   dwAction, fnProgress, ProgressInvokeSetting, Args): the same walk; the
///   action keeps explicit ACEs only for TREE_SEC_INFO_SET (1) and
///   TREE_SEC_INFO_RESET_KEEP_EXPLICIT (3) -- every other value, 7 included,
///   resets them (file_security_tree_action_probe).
void tree_named_security(Marshaler& m, SecurityInfoCtx& c, bool wide, bool set_form) {
    constexpr u32 SE_FILE_OBJECT = 1;
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 object_type = m.arg32(1);
    const u32 information = named_sd::expand_info(m.arg32(2));
    const GuestAddr owner = m.arg_ptr(3);
    const GuestAddr group = m.arg_ptr(4);
    const GuestAddr dacl = m.arg_ptr(5);
    const GuestAddr sacl = m.arg_ptr(6);
    const u32 mode = m.arg32(7);   // KeepExplicit / dwAction
    const GuestAddr progress = m.arg_ptr(8);
    const u32 invoke = m.arg32(9);
    const GuestAddr args = m.arg_ptr(10);
    const bool keep_explicit = set_form ? (mode == 1 || mode == 3) : mode != 0;
    if (name_ptr == 0) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);   // null_name
        return;
    }
    if (object_type != SE_FILE_OBJECT) {
        // tree_reset_badtype: SE_REGISTRY_KEY -> ERROR_INVALID_PARAMETER.
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);
        return;
    }
    if (c.vfs == nullptr) {
        m.set_return(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return;
    }
    const auto path = read_object_name(m, name_ptr, wide);
    if (!path.has_value()) {
        m.set_return(error_codes::ERROR_INVALID_NAME);
        return;
    }
    if (c.vfs->stat(*path).is_err()) {
        m.set_return(error_codes::ERROR_FILE_NOT_FOUND);       // tree_reset_missing
        return;
    }
    auto read_sid = [&m](GuestAddr sid, std::vector<u8>& bytes) -> bool {
        if (sid == 0) return true;
        if (SecurityStubs::is_valid_sid(m, sid) == 0) return false;
        const usize size = 8 + static_cast<usize>(m.read_u8(sid + 1).value_or(0)) * 4;
        bytes.resize(size);
        return m.memory().read_bytes(sid, bytes.data(), size).is_ok();
    };
    named_sd::Parts in;
    if (((information & named_sd::kOwner) && !read_sid(owner, in.owner)) ||
        ((information & named_sd::kGroup) && !read_sid(group, in.group))) {
        m.set_return(error_codes::ERROR_INVALID_DATA);
        return;
    }
    if (information & named_sd::kDacl) {
        in.dacl_present = true;
        in.dacl_null = dacl == 0;
        if (dacl != 0) {
            if (const u32 e = file_security::read_aclapi_acl(m, dacl, in.dacl_revision, in.dacl);
                e != error_codes::ERROR_SUCCESS) {
                m.set_return(e);
                return;
            }
        }
    }
    if (information & named_sd::kSaclClasses) {
        in.sacl_present = true;
        in.sacl_null = sacl == 0;
        if (sacl != 0) {
            if (const u32 e = file_security::read_aclapi_acl(m, sacl, in.sacl_revision, in.sacl);
                e != error_codes::ERROR_SUCCESS) {
                m.set_return(e);
                return;
            }
        }
    }
    const named_sd::Principal who = c.stubs.principal();
    TreeCallbackCtx cb{m, c.stubs, progress, args, wide};
    const u32 e = named_sd::tree_apply_file_sd(*c.vfs, *path, information, in, keep_explicit,
                                               who, invoke, progress ? tree_progress : nullptr,
                                               &cb);
    VITREO_TRACE("[advapi32] Tree%sNamedSecurityInfo%c(\"%s\", info=0x%x, mode=%u) -> %u\n",
                 set_form ? "Set" : "Reset", wide ? 'W' : 'A', path->c_str(), information,
                 mode, e);
    m.set_return(e);
}

void advapi32_TreeResetNamedSecurityInfoW(Marshaler& m, SecurityInfoCtx& c) { tree_named_security(m, c, true, false); }
void advapi32_TreeResetNamedSecurityInfoA(Marshaler& m, SecurityInfoCtx& c) { tree_named_security(m, c, false, false); }
void advapi32_TreeSetNamedSecurityInfoW(Marshaler& m, SecurityInfoCtx& c) { tree_named_security(m, c, true, true); }
void advapi32_TreeSetNamedSecurityInfoA(Marshaler& m, SecurityInfoCtx& c) { tree_named_security(m, c, false, true); }

constexpr ExportRow<SecurityInfoCtx> kSecurityInfoExports[] = {
    row<SecurityInfoCtx, advapi32_GetSecurityDescriptorDacl>("GetSecurityDescriptorDacl", 0, 16),
    row<SecurityInfoCtx, advapi32_GetSecurityDescriptorOwner>("GetSecurityDescriptorOwner", 0, 12),
    row<SecurityInfoCtx, advapi32_GetSecurityDescriptorControl>("GetSecurityDescriptorControl", 0, 12),
    row<SecurityInfoCtx, advapi32_GetNamedSecurityInfoW>("GetNamedSecurityInfoW", 0, 32),
    row<SecurityInfoCtx, advapi32_SetNamedSecurityInfoW>("SetNamedSecurityInfoW", 0, 28),
    row<SecurityInfoCtx, advapi32_GetNamedSecurityInfoA>("GetNamedSecurityInfoA", 0, 32),
    row<SecurityInfoCtx, advapi32_SetNamedSecurityInfoA>("SetNamedSecurityInfoA", 0, 28),
    row<SecurityInfoCtx, advapi32_TreeResetNamedSecurityInfoW>("TreeResetNamedSecurityInfoW", 0, 44),
    row<SecurityInfoCtx, advapi32_TreeResetNamedSecurityInfoA>("TreeResetNamedSecurityInfoA", 0, 44),
    row<SecurityInfoCtx, advapi32_TreeSetNamedSecurityInfoW>("TreeSetNamedSecurityInfoW", 0, 44),
    row<SecurityInfoCtx, advapi32_TreeSetNamedSecurityInfoA>("TreeSetNamedSecurityInfoA", 0, 44),
};

}  // namespace

void add_security_info_exports(DllExports& exports,
                               SecurityStubs& stubs,
                               capsule::Vfs* vfs) {
    // The handlers share ownership of the context (entries are copied
    // between DLLs).
    auto ctx = std::make_shared<SecurityInfoCtx>(SecurityInfoCtx{stubs, vfs});
    append_rows(exports, kSecurityInfoExports, std::move(ctx));
}

// A key's descriptor lives on the key itself (capsule RegNode), so a rename
// carries it along; RegRenameKey's own KEY_WRITE handle check is the
// registry's. Nothing about security prevents a rename.
bool registry_rename_security_supported(std::wstring_view path) {
    (void)path;
    return true;
}

namespace {

/// What RegGetKeySecurity / RegSetKeySecurity reach: the security stubs and
/// the registry thunks (both outlive the registry).
struct RegistryKeySecurityCtx {
    SecurityStubs& stubs;
    RegistryThunks& registry;
};

// Measured on Windows 11 (tools/oracle_probe/shlwapi_regsec_shell_probe.c,
// getsec_* / setsec_*, identical on x86 and x64):
//  - an HKEY naming no key is ERROR_INVALID_HANDLE; the predefined roots
//    are keys like any other;
//  - the last error is never touched (getsec_null lasterr=dead);
//  - SACL access needs ACCESS_SYSTEM_SECURITY on the handle
//    (ERROR_ACCESS_DENIED); the capsule registry grants no handle that
//    right, so the SACL is always refused here;
//  - SecurityInformation 0 succeeds and changes nothing.
// And (tools/oracle_probe/reg_handle_security_probe.c, x86 and x64):
//  - these check the HANDLE's granted access, as NtQuerySecurityObject /
//    NtSetSecurityObject do (Learn QuerySecurityAccessMask /
//    SetSecurityAccessMask): owner, group, DACL and label need
//    READ_CONTROL to read; DACL needs WRITE_DAC and owner, group and
//    label WRITE_OWNER to write; else ERROR_ACCESS_DENIED
//    (open_setvalue_reg_get, open_write_reg_set, open_writedac_reg_set).
constexpr u32 kErrorAccessDenied = 5, kErrorInvalidHandle = 6,
              kErrorInsufficientBuffer = 122, kErrorInvalidParameter = 87;
constexpr u32 kReadControl = 0x00020000u, kWriteDac = 0x00040000u,
              kWriteOwner = 0x00080000u;

// LSTATUS RegGetKeySecurity(HKEY, SECURITY_INFORMATION,
//     PSECURITY_DESCRIPTOR, LPDWORD) -- stdcall 16. Returns a
// self-relative copy holding exactly the requested components; a short
// buffer is ERROR_INSUFFICIENT_BUFFER with the size needed.
void advapi32_RegGetKeySecurity(Marshaler& m, RegistryKeySecurityCtx& c) {
    SecurityStubs& stubs = c.stubs;
    RegistryThunks& registry = c.registry;
    const u64 hkey = m.arg(0);
    const u32 info = named_sd::expand_info(m.arg32(1));
    const GuestAddr sd_out = m.arg_ptr(2);
    const GuestAddr size_ptr = m.arg_ptr(3);
    const auto object = registry.physical_key_path(hkey);
    if (!object.has_value()) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    if (size_ptr == 0) {
        m.set_return(kErrorInvalidParameter);   // getsec_nullcb
        return;
    }
    if ((info & named_sd::kSacl) != 0) {
        m.set_return(kErrorAccessDenied);       // getsec_sacl
        return;
    }
    if ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl | named_sd::kLabel)) != 0 &&
        (registry.key_handle_access(hkey).value_or(0) & kReadControl) == 0) {
        m.set_return(kErrorAccessDenied);       // open_setvalue_reg_get
        return;
    }
    named_sd::Parts parts;
    if (!stubs.key_security()->effective(*object, parts)) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    const std::vector<u8> sd = named_sd::build_sd(parts, info);
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    if (sd_out == 0 || capacity < sd.size()) {
        (void)m.write_u32(size_ptr, static_cast<u32>(sd.size()));
        m.set_return(kErrorInsufficientBuffer); // getsec_null / getsec_small
        return;
    }
    if (m.memory().write_bytes(sd_out, sd.data(), sd.size()).is_err()) {
        m.set_return(998u);                     // ERROR_NOACCESS
        return;
    }
    (void)m.write_u32(size_ptr, static_cast<u32>(sd.size()));
    m.set_return(error_codes::ERROR_SUCCESS);
}

// LSTATUS RegSetKeySecurity(HKEY, SECURITY_INFORMATION,
//     PSECURITY_DESCRIPTOR) -- stdcall 12. The descriptor may be absolute
// (component pointers; 20 bytes on x86, 40 on x64) or self-relative
// (offsets). Only the components SecurityInformation names are applied;
// DACL_SECURITY_INFORMATION with a descriptor that carries no DACL sets a
// NULL DACL (setsec_no_dacl_in_sd / after_no_dacl).
void advapi32_RegSetKeySecurity(Marshaler& m, RegistryKeySecurityCtx& c) {
    SecurityStubs& stubs = c.stubs;
    RegistryThunks& registry = c.registry;
    constexpr u16 kSeDaclPresent = 0x0004, kSeSaclPresent = 0x0010,
                  kSeDaclAutoInherited = 0x0400, kSeSaclAutoInherited = 0x0800,
                  kSeDaclProtected = 0x1000, kSeSaclProtected = 0x2000,
                  kSeSelfRelative = 0x8000;
    const u64 hkey = m.arg(0);
    const u32 raw_info = m.arg32(1);
    const u32 info = named_sd::expand_info(raw_info);
    const GuestAddr sd = m.arg_ptr(2);
    const auto object = registry.physical_key_path(hkey);
    if (!object.has_value()) {
        m.set_return(kErrorInvalidHandle);      // setsec_badkey
        return;
    }
    // RtlValidSecurityDescriptor: revision 1 and readable.
    if (sd == 0) {
        m.set_return(kErrorInvalidParameter);   // setsec_null_sd
        return;
    }
    const auto revision = m.read_u8(sd);
    const auto control_r = m.read_u16(sd + 2);
    if (revision.is_err() || control_r.is_err() || revision.value() != 1) {
        m.set_return(kErrorInvalidParameter);   // setsec_null_sd / setsec_invalid_sd
        return;
    }
    const u16 control = control_r.value();
    if ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl |
                 named_sd::kSaclClasses)) == 0) {
        m.set_return(error_codes::ERROR_SUCCESS);   // setsec_zero_info
        return;
    }
    if ((info & named_sd::kSacl) != 0) {
        m.set_return(kErrorAccessDenied);
        return;
    }
    {
        const u32 granted = registry.key_handle_access(hkey).value_or(0);
        if (((info & named_sd::kDacl) != 0 && (granted & kWriteDac) == 0) ||
            ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kLabel)) != 0 &&
             (granted & kWriteOwner) == 0)) {
            m.set_return(kErrorAccessDenied);   // open_write_reg_set
            return;
        }
    }
    // Component addresses, whatever the layout.
    auto component = [&](u32 index) -> GuestAddr {
        if ((control & kSeSelfRelative) != 0) {
            const u32 off = m.read_u32(sd + 4 + index * 4).value_or(0);
            return off == 0 ? 0 : sd + off;
        }
        const u32 width = m.cpu_is_64bit() ? 8u : 4u;
        return m.read_ptr(sd + width + index * width).value_or(0);
    };
    const GuestAddr owner = component(0), group = component(1);
    const GuestAddr sacl = (control & kSeSaclPresent) != 0 ? component(2) : 0;
    const GuestAddr dacl = (control & kSeDaclPresent) != 0 ? component(3) : 0;
    auto read_sid = [&m](GuestAddr sid, std::vector<u8>& bytes) -> bool {
        if (sid == 0) return true;
        if (SecurityStubs::is_valid_sid(m, sid) == 0) return false;
        const usize size = 8 + static_cast<usize>(m.read_u8(sid + 1).value_or(0)) * 4;
        bytes.resize(size);
        return m.memory().read_bytes(sid, bytes.data(), size).is_ok();
    };
    auto read_acl = [&m](GuestAddr acl, bool& is_null, u8& acl_revision,
                         std::vector<std::vector<u8>>& aces) -> bool {
        is_null = acl == 0;
        if (acl == 0) return true;
        const u16 size = m.read_u16(acl + 2).value_or(0);
        if (size < 8) return false;
        std::vector<u8> bytes(size);
        if (m.memory().read_bytes(acl, bytes.data(), size).is_err()) return false;
        return named_sd::parse_acl(bytes, acl_revision, aces);
    };
    named_sd::Parts in;
    if (((info & named_sd::kOwner) && !read_sid(owner, in.owner)) ||
        ((info & named_sd::kGroup) && !read_sid(group, in.group)) ||
        ((info & named_sd::kDacl) &&
         !read_acl(dacl, in.dacl_null, in.dacl_revision, in.dacl)) ||
        ((info & named_sd::kSaclClasses) &&
         !read_acl(sacl, in.sacl_null, in.sacl_revision, in.sacl))) {
        m.set_return(kErrorInvalidParameter);
        return;
    }
    named_sd::Principal who = stubs.principal();
    // Unlike the aclapi functions, NtSetSecurityObject does not enable
    // SE_RESTORE_NAME itself: an arbitrary owner needs it enabled already
    // (setsec_foreign_owner 1307 in a session that holds it disabled).
    who.has_restore_privilege =
        stubs.privilege_enabled(static_cast<Handle>(0xFFFFFFFCu), 18u);
    named_sd::Parts cur;
    if (!stubs.key_security()->effective(*object, cur)) {
        m.set_return(kErrorInvalidHandle);
        return;
    }
    // merge_components applies the aclapi rules (auto-inherit marking,
    // PROTECTED_* selectors); this is the low-level call, whose control
    // bits are the descriptor's own.
    const u16 before = cur.control;
    if (const u32 e = named_sd::merge_components(cur, info, in, who);
        e != error_codes::ERROR_SUCCESS) {
        m.set_return(e);                        // setsec_foreign_owner 1307
        return;
    }
    if ((info & named_sd::kDacl) != 0) {
        cur.control = static_cast<u16>(
            (cur.control & ~(kSeDaclAutoInherited | kSeDaclProtected)) |
            (control & (kSeDaclAutoInherited | kSeDaclProtected)));
    }
    if ((info & named_sd::kSaclClasses) != 0) {
        cur.control = static_cast<u16>(
            (cur.control & ~(kSeSaclAutoInherited | kSeSaclProtected)) |
            (before & (kSeSaclAutoInherited | kSeSaclProtected)));
    }
    // Stored as given: no re-inheritance, no propagation (after_regset_*).
    m.set_return(stubs.key_security()->store_low_level(*object, cur));
}

constexpr ExportRow<RegistryKeySecurityCtx> kRegistryKeySecurityExports[] = {
    row<RegistryKeySecurityCtx, advapi32_RegGetKeySecurity>("RegGetKeySecurity", 0, 16),
    row<RegistryKeySecurityCtx, advapi32_RegSetKeySecurity>("RegSetKeySecurity", 0, 12),
};

}  // namespace

void add_registry_key_security_exports(DllExports& exports, SecurityStubs& stubs,
                                       RegistryThunks& registry) {
    // Get/SetSecurityInfo on an HKEY reach the key's descriptor through this.
    stubs.attach_registry(registry);
    auto ctx = std::make_shared<RegistryKeySecurityCtx>(
        RegistryKeySecurityCtx{stubs, registry});
    append_rows(exports, kRegistryKeySecurityExports, std::move(ctx));
}

} // namespace vitreo::winapi::advapi32
