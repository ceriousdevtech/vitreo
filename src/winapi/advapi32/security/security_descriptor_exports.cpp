// SPDX-License-Identifier: LGPL-2.1-only

/// @file security_descriptor_exports.cpp
/// @brief advapi32 security-descriptor exports: SetFileSecurityA/W,
/// GetSecurityDescriptorLength, MakeSelfRelativeSD and MakeAbsoluteSD.
///
/// The two functions are separate because the event-source exports sit
/// between them in the registration order (see security_registration.cpp);
/// regrouping them would move thunk addresses.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

namespace {

/// The capsule VFS pointer add_set_file_security_exports received (held by
/// value; it may be null).
struct SetFileSecurityCtx {
    capsule::Vfs* vfs;
    SecurityStubs* stubs;
};

// BOOL SetFileSecurityA/W(LPCTSTR lpFileName,
//                         SECURITY_INFORMATION SecurityInformation,
//                         PSECURITY_DESCRIPTOR pSecurityDescriptor)
// Microsoft Learn (securitybaseapi!SetFileSecurityW): NtSetSecurityObject on
// the named file. The components replace the object's own; a DACL is stored
// protected and nothing is inherited or propagated (named_sd::
// set_object_file_sd). Measured:
//  - no component at all is ERROR_ACCESS_DENIED; unknown bits and the
//    (UN)PROTECTED_* flags alone change nothing and succeed
//    (advapi_sdapi_probe sfs_*); success leaves the last error alone
//    (file_security_probe sfs_*: err=dead);
//  - an owner the token may not assign: ERROR_INVALID_OWNER (sfs_owner_*,
//    limited); the audit SACL without SeSecurityPrivilege:
//    ERROR_PRIVILEGE_NOT_HELD (sfs_sacl, limited); the label needs neither;
//  - a malformed ACL is ERROR_INVALID_ACL (file_security_acl_header_probe
//    sfs_zero).
void set_file_security(Marshaler& m, bool ansi, capsule::Vfs* const vfs,
                       SecurityStubs* const stubs) {
    constexpr u32 OWNER_SECURITY_INFORMATION = 0x1;
    constexpr u32 DACL_SECURITY_INFORMATION = 0x4;
    constexpr u32 SACL_SECURITY_INFORMATION = 0x8;
    constexpr u32 component_information = 0x1Fu;   // OWNER..LABEL
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u32 information = static_cast<u32>(m.arg(1));
    const GuestAddr sd = m.arg_ptr(2);
    auto fail = [&m](u32 e) {
        set_last_error(e);
        m.set_return(0);
    };
    if (name_ptr == 0 || sd == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (information == 0) return fail(error_codes::ERROR_ACCESS_DENIED);
    const bool changes_nothing = (information & component_information) == 0;
    if (vfs == nullptr || stubs == nullptr) return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    auto path_result = ansi ? m.read_ansi_string(name_ptr) : m.read_wide_string(name_ptr);
    if (path_result.is_err()) return fail(error_codes::ERROR_INVALID_NAME);
    const std::string path = ansi ? capsule::ansi_to_utf8(path_result.value())
                                  : path_result.value();
    if (vfs->stat(path).is_err()) return fail(error_codes::ERROR_FILE_NOT_FOUND);
    const auto revision = m.read_u8(sd);
    if (revision.is_err() || revision.value() != 1) {
        return fail(error_codes::ERROR_INVALID_SECURITY_DESCR);
    }
    if (changes_nothing) {   // probe sfs_bogus_info: TRUE, nothing stored
        m.set_return(1);
        return;
    }
    named_sd::Parts in;
    if (const u32 e = file_security::capture_descriptor(m, sd, in); e != error_codes::ERROR_SUCCESS) {
        return fail(e);
    }
    const named_sd::Principal who = stubs->principal();
    if ((information & SACL_SECURITY_INFORMATION) != 0 && !who.has_security_privilege) {
        return fail(1314u);   // ERROR_PRIVILEGE_NOT_HELD
    }
    if ((information & OWNER_SECURITY_INFORMATION) != 0 && in.owner.empty()) {
        return fail(error_codes::ERROR_INVALID_SECURITY_DESCR);
    }
    if ((information & DACL_SECURITY_INFORMATION) != 0 && !in.dacl_present) {
        // A descriptor without SE_DACL_PRESENT sets a NULL DACL.
        in.dacl_present = true;
        in.dacl_null = true;
    }
    if (const u32 e = named_sd::set_object_file_sd(*vfs, path, information, in, who);
        e != error_codes::ERROR_SUCCESS) {
        return fail(e);
    }
    if ((information & DACL_SECURITY_INFORMATION) != 0) {
        named_sd::Parts now;
        if (named_sd::effective_file_sd(*vfs, path, who, now) == error_codes::ERROR_SUCCESS) {
            file_security::note_unenforced(path, now, who);
        }
    }
    ipc::ipc_log("SetFileSecurity%c path=\"%s\" info=0x%x -> TRUE", ansi ? 'A' : 'W',
                 path.c_str(), information);
    m.set_return(1);
}

void advapi32_SetFileSecurityA(Marshaler& m, SetFileSecurityCtx& c) { set_file_security(m, true, c.vfs, c.stubs); }

void advapi32_SetFileSecurityW(Marshaler& m, SetFileSecurityCtx& c) { set_file_security(m, false, c.vfs, c.stubs); }

constexpr ExportRow<SetFileSecurityCtx> kSetFileSecurityExports[] = {
    row<SetFileSecurityCtx, advapi32_SetFileSecurityA>("SetFileSecurityA", 0, 12),
    row<SetFileSecurityCtx, advapi32_SetFileSecurityW>("SetFileSecurityW", 18, 12),
};

}  // namespace

/// Registers SetFileSecurityA/W.
void add_set_file_security_exports(DllExports& exports, capsule::Vfs* vfs,
                                   SecurityStubs* stubs) {
    auto ctx = std::make_shared<SetFileSecurityCtx>(SetFileSecurityCtx{vfs, stubs});
    append_rows(exports, kSetFileSecurityExports, std::move(ctx));
}

namespace {

// DWORD GetSecurityDescriptorLength(PSECURITY_DESCRIPTOR)
// Absolute descriptors reference their components through pointers, so
// their serialized length is the fixed header plus each referenced SID or
// ACL. Self-relative descriptors already contain those components, and
// their length is the greatest referenced component end offset.
void advapi32_GetSecurityDescriptorLength(Marshaler& m) {
    constexpr u16 SE_SELF_RELATIVE = 0x8000;
    const GuestAddr descriptor = m.arg_ptr(0);
    const auto revision = m.read_u8(descriptor);
    const auto control_result = m.read_u16(descriptor + 2);
    if (descriptor == 0 || revision.is_err() ||
        control_result.is_err() || revision.value() != 1) {
        m.set_return(0);
        return;
    }

    auto sid_length = [&](GuestAddr sid) -> std::optional<u32> {
        if (sid == 0) return 0u;
        const auto count = m.read_u8(sid + 1);
        if (count.is_err()) return std::nullopt;
        return 8u + 4u * static_cast<u32>(count.value());
    };
    auto acl_length = [&](GuestAddr acl) -> std::optional<u32> {
        if (acl == 0) return 0u;
        const auto size = m.read_u16(acl + 2);
        if (size.is_err() || size.value() < 8) return std::nullopt;
        return size.value();
    };

    const u16 control = control_result.value();
    u32 length = (control & SE_SELF_RELATIVE) != 0
                     ? 20u
                     : (m.cpu_is_64bit() ? 40u : 20u);
    if ((control & SE_SELF_RELATIVE) != 0) {
        for (u32 index = 0; index < 4; ++index) {
            const auto offset = m.read_u32(descriptor + 4 + index * 4);
            if (offset.is_err()) {
                m.set_return(0);
                return;
            }
            if (offset.value() == 0) continue;
            const auto component = index < 2
                ? sid_length(descriptor + offset.value())
                : acl_length(descriptor + offset.value());
            if (!component.has_value()) {
                m.set_return(0);
                return;
            }
            length = std::max(length, offset.value() + *component);
        }
    } else {
        const u32 pointer_base = m.cpu_is_64bit() ? 8u : 4u;
        const u32 pointer_size = m.cpu_is_64bit() ? 8u : 4u;
        for (u32 index = 0; index < 4; ++index) {
            const auto pointer =
                m.read_ptr(descriptor + pointer_base +
                           index * pointer_size);
            if (pointer.is_err()) {
                m.set_return(0);
                return;
            }
            const auto component = index < 2
                ? sid_length(pointer.value())
                : acl_length(pointer.value());
            if (!component.has_value()) {
                m.set_return(0);
                return;
            }
            length += *component;
        }
    }

    VITREO_TRACE(
        "[advapi32] GetSecurityDescriptorLength(sd=0x%llx "
        "self_relative=%u) -> %u\n",
        static_cast<unsigned long long>(descriptor),
        (control & SE_SELF_RELATIVE) != 0 ? 1u : 0u, length);
    m.set_return(length);
}

// BOOL MakeSelfRelativeSD(PSECURITY_DESCRIPTOR pAbsoluteSD,
//                         PSECURITY_DESCRIPTOR pSelfRelativeSD,
//                         LPDWORD lpdwBufferLength)
void advapi32_MakeSelfRelativeSD(Marshaler& m) {
    constexpr u16 SE_SELF_RELATIVE = 0x8000;
    const GuestAddr absolute_sd = m.arg_ptr(0);
    const GuestAddr relative_sd = m.arg_ptr(1);
    const GuestAddr size_ptr = m.arg_ptr(2);
    if (absolute_sd == 0 || size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto revision = m.read_u8(absolute_sd);
    const auto sbz1 = m.read_u8(absolute_sd + 1);
    const auto control_result = m.read_u16(absolute_sd + 2);
    const auto capacity = m.read_u32(size_ptr);
    if (revision.is_err() || sbz1.is_err() ||
        control_result.is_err() || capacity.is_err() ||
        revision.value() != 1 ||
        (control_result.value() & SE_SELF_RELATIVE) != 0) {
        set_last_error(error_codes::ERROR_INVALID_DATA);
        m.set_return(0);
        return;
    }

    const u32 pointer_base = m.cpu_is_64bit() ? 8u : 4u;
    const u32 pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    std::array<std::vector<u8>, 4> components;
    u32 required = 20;
    for (u32 index = 0; index < components.size(); ++index) {
        const auto pointer =
            m.read_ptr(absolute_sd + pointer_base +
                       index * pointer_size);
        if (pointer.is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
        if (pointer.value() == 0) continue;

        u32 size = 0;
        if (index < 2) {
            const auto sid_revision = m.read_u8(pointer.value());
            const auto count = m.read_u8(pointer.value() + 1);
            if (sid_revision.is_err() || count.is_err() ||
                sid_revision.value() != 1 || count.value() > 15) {
                set_last_error(error_codes::ERROR_INVALID_SID);
                m.set_return(0);
                return;
            }
            size = 8u + 4u * static_cast<u32>(count.value());
        } else {
            const auto acl_size = m.read_u16(pointer.value() + 2);
            if (acl_size.is_err() || acl_size.value() < 8) {
                set_last_error(error_codes::ERROR_INVALID_ACL);
                m.set_return(0);
                return;
            }
            size = acl_size.value();
        }

        components[index].resize(size);
        if (m.memory().read_bytes(pointer.value(),
                                  components[index].data(),
                                  size).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
        required += size;
    }

    if (m.write_u32(size_ptr, required).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    if (relative_sd == 0 || capacity.value() < required) {
        VITREO_TRACE(
            "[advapi32] MakeSelfRelativeSD absolute=0x%llx "
            "relative=0x%llx size_ptr=0x%llx capacity=%u "
            "required=%u -> FALSE ERROR_INSUFFICIENT_BUFFER\n",
            static_cast<unsigned long long>(absolute_sd),
            static_cast<unsigned long long>(relative_sd),
            static_cast<unsigned long long>(size_ptr),
            capacity.value(), required);
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    std::vector<u8> relative(required, 0);
    relative[0] = revision.value();
    relative[1] = sbz1.value();
    const u16 relative_control =
        control_result.value() | SE_SELF_RELATIVE;
    std::memcpy(relative.data() + 2, &relative_control,
                sizeof(relative_control));
    u32 next = 20;
    for (u32 index = 0; index < components.size(); ++index) {
        if (components[index].empty()) continue;
        std::memcpy(relative.data() + 4 + index * sizeof(u32),
                    &next, sizeof(next));
        std::memcpy(relative.data() + next,
                    components[index].data(),
                    components[index].size());
        next += static_cast<u32>(components[index].size());
    }
    if (m.memory().write_bytes(relative_sd, relative.data(),
                               relative.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    VITREO_TRACE(
        "[advapi32] MakeSelfRelativeSD absolute=0x%llx "
        "relative=0x%llx size_ptr=0x%llx capacity=%u size=%u -> "
        "TRUE\n",
        static_cast<unsigned long long>(absolute_sd),
        static_cast<unsigned long long>(relative_sd),
        static_cast<unsigned long long>(size_ptr), capacity.value(),
        required);
    m.set_return(1);
}

// BOOL MakeAbsoluteSD(PSECURITY_DESCRIPTOR pSelfRelativeSD,
//     PSECURITY_DESCRIPTOR pAbsoluteSD, LPDWORD pAbsoluteSDSize,
//     PACL pDacl, LPDWORD pDaclSize, PACL pSacl, LPDWORD pSaclSize,
//     PSID pOwner, LPDWORD pOwnerSize, PSID pGroup, LPDWORD pGroupSize)
void advapi32_MakeAbsoluteSD(Marshaler& m) {
    constexpr u16 SE_SELF_RELATIVE = 0x8000;

    const GuestAddr relative_sd = m.arg_ptr(0);
    const GuestAddr absolute_sd = m.arg_ptr(1);
    const GuestAddr absolute_size_ptr = m.arg_ptr(2);
    const std::array<GuestAddr, 4> output_buffers = {
        m.arg_ptr(7), m.arg_ptr(9), m.arg_ptr(5), m.arg_ptr(3)
    };
    const std::array<GuestAddr, 4> output_size_ptrs = {
        m.arg_ptr(8), m.arg_ptr(10), m.arg_ptr(6), m.arg_ptr(4)
    };

    if (relative_sd == 0 || absolute_size_ptr == 0 ||
        std::ranges::any_of(output_size_ptrs,
            [](GuestAddr ptr) { return ptr == 0; })) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto revision = m.read_u8(relative_sd);
    const auto sbz1 = m.read_u8(relative_sd + 1);
    const auto control_result = m.read_u16(relative_sd + 2);
    if (revision.is_err() || sbz1.is_err() ||
        control_result.is_err() || revision.value() != 1 ||
        (control_result.value() & SE_SELF_RELATIVE) == 0) {
        set_last_error(error_codes::ERROR_INVALID_DATA);
        m.set_return(0);
        return;
    }

    std::array<u32, 4> component_offsets{};
    for (u32 index = 0; index < component_offsets.size(); ++index) {
        const auto offset =
            m.read_u32(relative_sd + 4 + index * sizeof(u32));
        if (offset.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_DATA);
            m.set_return(0);
            return;
        }
        component_offsets[index] = offset.value();
    }

    std::array<std::vector<u8>, 4> components;
    for (u32 index = 0; index < components.size(); ++index) {
        if (component_offsets[index] == 0) continue;
        const GuestAddr component =
            relative_sd + component_offsets[index];
        u32 size = 0;
        if (index < 2) {
            const auto sid_revision = m.read_u8(component);
            const auto subauthority_count = m.read_u8(component + 1);
            if (sid_revision.is_err() ||
                subauthority_count.is_err() ||
                sid_revision.value() != 1 ||
                subauthority_count.value() > 15) {
                set_last_error(error_codes::ERROR_INVALID_SID);
                m.set_return(0);
                return;
            }
            size = 8 + 4 * static_cast<u32>(
                subauthority_count.value());
        } else {
            const auto acl_size = m.read_u16(component + 2);
            if (acl_size.is_err() || acl_size.value() < 8) {
                set_last_error(error_codes::ERROR_INVALID_ACL);
                m.set_return(0);
                return;
            }
            size = acl_size.value();
        }

        components[index].resize(size);
        if (m.memory().read_bytes(
                component, components[index].data(), size).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }

    const u32 absolute_size = m.cpu_is_64bit() ? 40u : 20u;
    const auto absolute_capacity =
        m.read_u32(absolute_size_ptr);
    if (absolute_capacity.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    bool insufficient =
        absolute_sd == 0 || absolute_capacity.value() < absolute_size;
    std::array<u32, 4> component_capacities{};
    for (u32 index = 0; index < components.size(); ++index) {
        const auto capacity = m.read_u32(output_size_ptrs[index]);
        if (capacity.is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
        component_capacities[index] = capacity.value();
        const u32 required =
            static_cast<u32>(components[index].size());
        if (required != 0 &&
            (output_buffers[index] == 0 ||
             component_capacities[index] < required)) {
            insufficient = true;
        }
    }

    if (m.write_u32(absolute_size_ptr, absolute_size).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    for (u32 index = 0; index < components.size(); ++index) {
        if (m.write_u32(
                output_size_ptrs[index],
                static_cast<u32>(components[index].size())).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }

    if (insufficient) {
        VITREO_TRACE(
            "[advapi32] MakeAbsoluteSD size query -> "
            "sd=%u owner=%zu group=%zu sacl=%zu dacl=%zu\n",
            absolute_size, components[0].size(),
            components[1].size(), components[2].size(),
            components[3].size());
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    for (u32 index = 0; index < components.size(); ++index) {
        if (!components[index].empty() &&
            m.memory().write_bytes(
                output_buffers[index], components[index].data(),
                components[index].size()).is_err()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
    }

    std::vector<u8> absolute(absolute_size, 0);
    absolute[0] = revision.value();
    absolute[1] = sbz1.value();
    const u16 absolute_control =
        control_result.value() &
        static_cast<u16>(~SE_SELF_RELATIVE);
    std::memcpy(absolute.data() + 2, &absolute_control,
                sizeof(absolute_control));
    const usize pointer_offset = m.cpu_is_64bit() ? 8u : 4u;
    const usize pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    for (usize index = 0; index < output_buffers.size(); ++index) {
        const u64 pointer = components[index].empty()
            ? 0
            : output_buffers[index];
        std::memcpy(absolute.data() + pointer_offset +
                        index * pointer_size,
                    &pointer, pointer_size);
    }
    if (m.memory().write_bytes(
            absolute_sd, absolute.data(), absolute.size()).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }

    VITREO_TRACE(
        "[advapi32] MakeAbsoluteSD relative=0x%llx "
        "absolute=0x%llx -> TRUE\n",
        static_cast<unsigned long long>(relative_sd),
        static_cast<unsigned long long>(absolute_sd));
    m.set_return(1);
}

constexpr ExportRow<void> kSdLayoutExports[] = {
    row<void, advapi32_GetSecurityDescriptorLength>("GetSecurityDescriptorLength", 0, 4),
    row<void, advapi32_MakeSelfRelativeSD>("MakeSelfRelativeSD", 0, 12),
    row<void, advapi32_MakeAbsoluteSD>("MakeAbsoluteSD", 0, 44),
};

}  // namespace

/// Registers GetSecurityDescriptorLength, MakeSelfRelativeSD,
/// MakeAbsoluteSD.
void add_sd_layout_exports(DllExports& exports) {
    append_rows(exports, kSdLayoutExports);
}

void call_make_self_relative_sd(Marshaler& m) { advapi32_MakeSelfRelativeSD(m); }

} // namespace vitreo::winapi::advapi32
