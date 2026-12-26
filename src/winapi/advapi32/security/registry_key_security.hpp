// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file registry_key_security.hpp
/// @brief The security descriptor every registry key carries, and the access
///        check opening or creating a key makes against it.
///
/// Contract: Learn "Registry Key Security and Access Rights", "ACE
/// Inheritance Rules", "Security Descriptors for New Objects",
/// SetSecurityInfo / SetNamedSecurityInfo (propagation to existing children)
/// and RegSetKeySecurity (none). What Learn leaves open is measured by
/// tools/oracle_probe/reg_default_security_probe.c (tests/oracle_data copy,
/// x86 = x64, elevated Windows 11):
///  - the hive roots and well-known keys carry the descriptors in
///    kHiveDefaults; every other key's DACL is inherited;
///  - inheritance into a key (always a container): a CONTAINER_INHERIT ACE
///    applies to the key and is kept inheritable, an OBJECT_INHERIT-only ACE
///    is kept inherit-only, NO_PROPAGATE ends the chain; CREATOR OWNER/GROUP
///    and generic rights give an effective copy (SID substituted, rights
///    mapped through the key GENERIC_MAPPING) plus a generic inherit-only copy;
///  - auto-inherit mode (the parent's DACL has SE_DACL_AUTO_INHERITED): the
///    child is marked SE_DACL_AUTO_INHERITED, inherited ACEs carry
///    INHERITED_ACE, and an inherited ACE already granted by an earlier one
///    (same type, SID and mask, flags a subset) is dropped (new_hklm: no
///    owner copy of CREATOR OWNER beside BA's own ACE). Without it the
///    copies keep the parent's flags unmarked and nothing is dropped
///    (after_regset_new_f);
///  - SetSecurityInfo / SetNamedSecurityInfo keep the caller's explicit ACEs,
///    add the inherited ones unless the DACL is protected, and re-inherit
///    every existing subkey; RegSetKeySecurity stores what it is given and
///    leaves subkeys as they are (after_regset_b/c);
///  - opening needs the rights the DACL grants (owner: READ_CONTROL and
///    WRITE_DAC); creating a subkey needs KEY_CREATE_SUB_KEY on the parent
///    (create_under_protected_b 5).
///
/// Keys the guest never gave a descriptor store none and inherit
/// dynamically, which equals Windows' static inheritance except under a key
/// later changed by RegSetKeySecurity, whose direct unstored subkeys are
/// therefore given a snapshot of their old descriptor first. Such keys
/// report the owner and group of their nearest ancestor with a descriptor.
///
/// Known differences (documented, not approximated in access):
///  - HKCU\Software\Classes subkeys show INHERITED_ACE on Windows although
///    the parent is not auto-inherited (its own hive); here they do not.
///  - Registry virtualization (VirtualStore) is not modelled: a write a
///    legacy non-elevated process makes under HKLM\SOFTWARE fails with
///    ERROR_ACCESS_DENIED and a one-time UNIMPLEMENTED line.
///  - A capsule whose hives predate key security (Registry::
///    key_security_legacy) reports descriptors but does not enforce them:
///    its installers ran without stored descriptors.

#include <vitreo/common.hpp>

#include "capsule/registry/registry.hpp"
#include "winapi/advapi32/security/named_security.hpp"

#include <string>
#include <vector>

namespace vitreo::winapi::inline advapi32 {

class SecurityStubs;

/// Implements the descriptor model; RegistryThunks asks it about opens and
/// creates (KeyAccessPolicy), the security exports read and write through it.
class RegistryKeySecurity {
public:
    using KeyPath = capsule::Registry::KeyPath;

    RegistryKeySecurity(SecurityStubs& stubs, capsule::Registry& registry)
        : m_stubs(stubs), m_registry(registry) {}

    /// The key's descriptor: stored, a hive default, or inherited.
    /// False when the key does not exist.
    [[nodiscard]] bool effective(const KeyPath& path, named_sd::Parts& out);

    /// RegSetKeySecurity: store `parts` as given (no re-inheritance, no
    /// propagation). Direct unstored subkeys keep their old descriptor.
    [[nodiscard]] u32 store_low_level(const KeyPath& path, const named_sd::Parts& parts);

    /// SetSecurityInfo / SetNamedSecurityInfo: merge `in` (the components
    /// `info` names) by the aclapi rules, re-inherit and propagate.
    [[nodiscard]] u32 set_aclapi(const KeyPath& path, u32 info, const named_sd::Parts& in);

    /// What aclapi's reopen of the key by name needs before it reads
    /// (`write` false) or writes the components `info` names: READ_CONTROL
    /// (and ACCESS_SYSTEM_SECURITY for the SACL), WRITE_DAC for the DACL,
    /// WRITE_OWNER for owner, group or label, checked against the key's DACL.
    [[nodiscard]] u32 check_by_name(const KeyPath& path, u32 info, bool write);

    /// Access check for opening the key at `path` with `desired` (generic
    /// rights and MAXIMUM_ALLOWED allowed). Returns ERROR_SUCCESS with the
    /// granted access, or a Win32 error.
    [[nodiscard]] u32 check_open(const KeyPath& path, u32 desired, u32& granted);

    /// Creating the key `child` (which does not exist yet) under `parent`:
    /// checks KEY_CREATE_SUB_KEY on the parent and computes the descriptor
    /// the new key gets (`creator_sd`, self-relative, may be empty). On
    /// success `new_sd` holds what to store (empty: inherit dynamically) and
    /// `granted` the access the new handle gets.
    [[nodiscard]] u32 check_create(const KeyPath& parent, u32 desired,
                                   const std::vector<u8>& creator_sd,
                                   std::vector<u8>& new_sd, u32& granted);

    /// Learn "Registry Key Security and Access Rights" GENERIC_MAPPING.
    [[nodiscard]] static u32 map_key_generic(u32 mask) noexcept;

    /// The ACEs (and control) a key inherits from `parent`. `force_auto`:
    /// aclapi (Set*SecurityInfo and its propagation) always inherits in
    /// auto-inherit mode, whatever the parent's control says.
    static void inherit_into(named_sd::Parts& child, const named_sd::Parts& parent,
                             bool force_auto = false);

private:
    [[nodiscard]] bool hive_default(const KeyPath& path, named_sd::Parts& out);
    [[nodiscard]] u32 access(const named_sd::Parts& sd, u32 desired, u32& granted);
    void propagate(const KeyPath& path, const named_sd::Parts& parent, usize& budget);
    void note_virtualization_gap(const KeyPath& path, u32 desired);

    SecurityStubs& m_stubs;
    capsule::Registry& m_registry;
};

} // namespace vitreo::winapi::advapi32
