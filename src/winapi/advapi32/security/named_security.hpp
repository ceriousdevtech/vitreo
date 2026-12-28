// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file named_security.hpp
/// @brief Security-descriptor model behind Get/SetNamedSecurityInfoW.
///
/// The file and directory part of this model is the capsule's NTFS security
/// contract, measured on Windows (tools/oracle_probe/file_security_*.c,
/// Windows 11, x86 = x64, limited and elevated tokens).
///
/// Semantics measured on Windows 10 (tools/oracle_probe/advapi_acl_probe.c):
///  - Set replaces only the components named in SecurityInfo;
///  - an empty DACL is stored as-is (deny all);
///  - PROTECTED_/UNPROTECTED_DACL_SECURITY_INFORMATION drive SE_DACL_PROTECTED
///    and whether the parent's inheritable ACEs are merged in (after the
///    explicit ones), and a new inheritable ACE propagates to existing
///    children;
///  - a file with no stored descriptor carries the ACEs it inherited.
///  - SACL classes (audit, mandatory label, resource attribute, scoped policy,
///    trust label) are selected independently by their *_SECURITY_INFORMATION
///    bit.

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <vector>

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::named_sd {

// SECURITY_INFORMATION bits (winnt.h).
inline constexpr u32 kOwner = 0x00000001;
inline constexpr u32 kGroup = 0x00000002;
inline constexpr u32 kDacl = 0x00000004;
inline constexpr u32 kSacl = 0x00000008;
inline constexpr u32 kLabel = 0x00000010;
inline constexpr u32 kAttribute = 0x00000020;
inline constexpr u32 kScope = 0x00000040;
inline constexpr u32 kTrustLabel = 0x00000080;
inline constexpr u32 kBackup = 0x00010000;
inline constexpr u32 kProtectedDacl = 0x80000000;
inline constexpr u32 kProtectedSacl = 0x40000000;
inline constexpr u32 kUnprotectedDacl = 0x20000000;
inline constexpr u32 kUnprotectedSacl = 0x10000000;
/// Every SACL class selector.
inline constexpr u32 kSaclClasses = kSacl | kLabel | kAttribute | kScope | kTrustLabel;

// SECURITY_DESCRIPTOR_CONTROL bits.
inline constexpr u16 kSeDaclPresent = 0x0004;
inline constexpr u16 kSeSaclPresent = 0x0010;
inline constexpr u16 kSeDaclAutoInherited = 0x0400;
inline constexpr u16 kSeSaclAutoInherited = 0x0800;
inline constexpr u16 kSeDaclProtected = 0x1000;
inline constexpr u16 kSeSaclProtected = 0x2000;
inline constexpr u16 kSeSelfRelative = 0x8000;

/// A self-relative security descriptor taken apart.
struct Parts {
    std::vector<u8> owner;              ///< empty = absent
    std::vector<u8> group;              ///< empty = absent
    bool dacl_present{false};
    bool dacl_null{false};              ///< present with a NULL ACL
    u8 dacl_revision{2};
    std::vector<std::vector<u8>> dacl;  ///< raw ACEs
    bool sacl_present{false};
    bool sacl_null{false};
    u8 sacl_revision{2};
    std::vector<std::vector<u8>> sacl;
    u16 control{0};                     ///< only the protected/auto-inherited bits
};

/// Who is asking: the effective token's user, the groups it may assign as
/// owner, and the privileges it holds (present, enabled or not -- the aclapi
/// functions enable SE_SECURITY_NAME / SE_RESTORE_NAME themselves).
struct Principal {
    std::vector<u8> user;
    std::vector<u8> owner;              ///< TokenOwner (empty = user)
    std::vector<u8> primary_group;      ///< TokenPrimaryGroup (empty = user)
    bool default_dacl_present{false};   ///< TokenDefaultDacl is not NULL
    std::vector<std::vector<u8>> default_dacl; ///< its ACEs
    std::vector<std::vector<u8>> owner_groups;
    std::vector<std::vector<u8>> alias_groups; ///< SAM aliases the user is in
    bool has_security_privilege{false};
    bool has_restore_privilege{false};
};

[[nodiscard]] bool parse_sd(std::span<const u8> sd, Parts& out);
[[nodiscard]] bool parse_acl(std::span<const u8> acl, u8& revision,
                             std::vector<std::vector<u8>>& aces);
[[nodiscard]] std::vector<u8> build_acl(u8 revision,
                                        const std::vector<std::vector<u8>>& aces);
/// Serialise only the components selected by `info` (SACL ACEs filtered to
/// the selected classes). A SACL without ACEs of the selected classes is left
/// out for files and keys; a kernel object that has one reports it empty, and
/// one that has none still reports SE_SACL_AUTO_INHERITED
/// (kernel_object_security_probe token_after_nullsacl, event_label).
[[nodiscard]] std::vector<u8> build_sd(const Parts& parts, u32 info, bool kernel_object = false);

/// SecurityInfo bit selecting an ACE of `type` inside a SACL.
[[nodiscard]] u32 sacl_class_of(u8 ace_type) noexcept;

/// Normalise BACKUP_SECURITY_INFORMATION into its component bits.
[[nodiscard]] u32 expand_info(u32 info) noexcept;

/// The descriptor a file or directory carries: the stored one, or the one it
/// inherited from its nearest ancestor. Returns a Win32 error.
[[nodiscard]] u32 effective_file_sd(capsule::Vfs& vfs, const std::string& path,
                                    const Principal& who, Parts& out);

/// Apply SetNamedSecurityInfo to a file object. `in` holds the components
/// the caller passed (only those selected by `info` are read). Returns a
/// Win32 error.
[[nodiscard]] u32 set_file_sd(capsule::Vfs& vfs, const std::string& path,
                              u32 info, const Parts& in, const Principal& who);

/// The same merge for objects without an inheritance hierarchy (registry
/// names, kernel objects): update `current` in place.
[[nodiscard]] u32 merge_components(Parts& current, u32 info, const Parts& in,
                                   const Principal& who);

// ---- File and directory objects (NTFS semantics) ----

/// Map the generic rights of the explicit ACEs a caller supplies for a file
/// object the way the kernel stores them (file_security_probe base_set,
/// sa_gen, sa_dir): an ACE that applies to the object and carries generic
/// bits is mapped in place, or, when a container also passes it on, split
/// into the mapped effective ACE and an INHERIT_ONLY copy keeping the
/// generic mask.
void normalize_explicit(std::vector<std::vector<u8>>& aces, bool container);

/// Descriptor of the object created at `path` when the creator supplied
/// `supplied` (lpSecurityAttributes->lpSecurityDescriptor, ObjectAttributes
/// ->SecurityDescriptor); nullptr when none. Stores it as the object's own
/// when anything was supplied; an object created without one keeps no
/// descriptor of its own and inherits on demand (same result). Win32 error.
[[nodiscard]] u32 assign_new_file_sd(capsule::Vfs& vfs, const std::string& path,
                                     bool is_directory, const Parts* supplied,
                                     const Principal& who);

/// Check a supplied creation descriptor before the object exists (owner
/// assignability, SACL privilege). Win32 error.
[[nodiscard]] u32 check_new_file_sd(const Parts& supplied, const Principal& who);

/// NtSetSecurityObject / SetFileSecurity: replace the components selected
/// by `info` on the object only. A DACL is stored as given and protected; no
/// inheritance is computed and nothing propagates to children (children
/// keep the descriptor they had). Win32 error.
[[nodiscard]] u32 set_object_file_sd(capsule::Vfs& vfs, const std::string& path,
                                     u32 info, const Parts& in, const Principal& who);

/// Give `path` a descriptor of its own equal to the one it has now (before
/// a move to another directory, or before its parent changes without
/// propagation). No-op when it already has one.
void materialize_file_sd(capsule::Vfs& vfs, const std::string& path,
                         const Principal& who);

/// One Tree*NamedSecurityInfo progress event: the object's name, its status,
/// the current PROG_INVOKE_SETTING and whether its security was set; the
/// callback returns the new PROG_INVOKE_SETTING.
using TreeProgress = u32 (*)(void* ctx, const std::string& name, u32 status,
                             u32 invoke_setting, bool security_set);

/// TreeResetNamedSecurityInfo / TreeSetNamedSecurityInfo on a file tree:
/// the root gets `in` as SetNamedSecurityInfo would apply it; every object
/// below loses its protection (and, unless `keep_explicit`, its explicit
/// ACEs), takes the owner/group when selected, and re-inherits. Events are
/// reported in the order Windows reports them
/// (file_security_tree_walk_probe). Win32 error.
[[nodiscard]] u32 tree_apply_file_sd(capsule::Vfs& vfs, const std::string& root,
                                     u32 info, const Parts& in, bool keep_explicit,
                                     const Principal& who, u32 invoke_setting,
                                     TreeProgress progress, void* progress_ctx);

/// The well-known descriptor of a directory of the capsule's default tree
/// (C:\, Program Files, Windows, ProgramData, Users, the profile root ...),
/// measured on Windows 11 and rebuilt from the capsule's own SIDs. False when
/// `path` is not one of them.
[[nodiscard]] bool default_tree_sd(const std::string& path, const Principal& who,
                                   Parts& out);

/// Access a trustee is granted by `aces` (GetEffectiveRightsFromAcl rules
/// measured on Windows: inherit-only ACEs ignored, inherited denies applied,
/// Everyone and the trustee's SAM aliases count, token-only groups do not).
[[nodiscard]] u32 effective_rights(const std::vector<std::vector<u8>>& aces,
                                   std::span<const u8> trustee,
                                   const std::vector<std::vector<u8>>& trustee_aliases);

} // namespace vitreo::winapi::named_sd
