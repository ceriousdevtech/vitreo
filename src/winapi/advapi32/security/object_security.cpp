// SPDX-License-Identifier: LGPL-2.1-only

/// @file object_security.cpp
/// @brief advapi32!GetSecurityInfo / SetSecurityInfo on object handles.
///
/// Contract: Learn aclapi GetSecurityInfo / SetSecurityInfo, and what
/// tools/oracle_probe/advapi_sdapi_probe.c measures (gsi_* / ssi_* lines):
///  - handle 0 -> ERROR_INVALID_HANDLE (last error untouched); any other
///    handle that names no object -> ERROR_INVALID_HANDLE (also the last error);
///  - an unnamed synchronisation object has no security at all: Get returns
///    an empty descriptor, Set fails with ERROR_NO_SECURITY_ON_OBJECT;
///  - SACL access through a handle needs ACCESS_SYSTEM_SECURITY on that
///    handle (ERROR_ACCESS_DENIED); the mandatory label does not;
///  - Get writes only the requested out-parameters and leaves
///    ERROR_INSUFFICIENT_BUFFER as the last error; Set leaves it untouched;
///  - the descriptor belongs to the object (a duplicated handle sees it), an
///    empty DACL stays empty (deny all), PROTECTED_DACL_SECURITY_INFORMATION
///    sets SE_DACL_PROTECTED and it persists, generic rights in an event's
///    DACL are mapped through the event type's GENERIC_MAPPING.
/// Registry key handles (tools/oracle_probe/reg_handle_security_probe.c,
/// identical on x86 and x64) carry the KEY's descriptor, the one
/// RegGetKeySecurity and Get/SetNamedSecurityInfoW see:
///  - SE_REGISTRY_KEY ignores the handle's granted access (aclapi reopens the
///    key by name): a KEY_WRITE or KEY_SET_VALUE handle reads and writes the
///    DACL and owner. Get leaves the last error alone; a successful Set leaves
///    ERROR_NO_TOKEN (1008);
///  - SE_REGISTRY_WOW64_32KEY / _64KEY name keys only by path: through a
///    handle they are ERROR_INVALID_PARAMETER, last error untouched;
///  - SE_KERNEL_OBJECT reaches the same descriptor but checks the handle:
///    READ_CONTROL to read, WRITE_DAC / WRITE_OWNER to write, failing with
///    ERROR_ACCESS_DENIED as the last error too.
/// Every object type checks the handle the way NtQuerySecurityObject /
/// NtSetSecurityObject do (Learn QuerySecurityAccessMask /
/// SetSecurityAccessMask): owner, group, DACL and label need READ_CONTROL to
/// read; DACL needs WRITE_DAC, owner, group and label WRITE_OWNER to write.

#include "winapi/advapi32/registry/registry.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/advapi32/security/registry_key_security.hpp"
#include "winapi/advapi32/security/file_security.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/object_security.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"

#include "ipc/process_handle.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <unistd.h>

namespace vitreo::winapi::inline advapi32 {

namespace {

constexpr u32 kErrorNoSecurityOnObject = 1350;   // ERROR_NO_SECURITY_ON_OBJECT
constexpr u32 kErrorNoToken = 1008;              // ERROR_NO_TOKEN
constexpr u32 kErrorInvalidLabel = 1299;         // ERROR_INVALID_LABEL
constexpr u32 kErrorUnknownRevision = 1305;      // ERROR_UNKNOWN_REVISION
constexpr u32 kErrorInvalidSecurityDescr = 1338; // ERROR_INVALID_SECURITY_DESCR
constexpr u32 kAccessSystemSecurity = 0x01000000u;
constexpr u32 kReadControl = 0x00020000u, kWriteDac = 0x00040000u, kWriteOwner = 0x00080000u;

/// Descriptors keyed by the object a handle names (not the handle value),
/// with entries dropped once no handle to the object remains.
struct ObjectSecurityStore {
    using Key = std::tuple<const HandleTable*, const void*, HandleType>;
    struct Entry {
        named_sd::Parts parts;
        u64 identity{0};   ///< object_identity() when stored
        /// Objects that are not in the handle table's own object slot (tokens):
        /// the entry lives as long as they do.
        std::weak_ptr<const void> owner;
        bool owned{false};
    };
    std::mutex mutex;
    std::map<Key, Entry> by_object;
};

ObjectSecurityStore& store() {
    static auto* s = new ObjectSecurityStore();
    return *s;
}

void sweep_locked(ObjectSecurityStore& s, const HandleTable& handles) {
    for (auto it = s.by_object.begin(); it != s.by_object.end();) {
        // HandleType::Invalid keys name objects outside the handle table
        // (pseudo handles, window objects, predefined registry keys).
        const auto& [table, object, type] = it->first;
        const bool gone = it->second.owned
            ? it->second.owner.expired()
            : table == &handles && type != HandleType::Invalid &&
                  handles.count_object(const_cast<void*>(object), type) == 0;
        if (gone) {
            it = s.by_object.erase(it);
        } else {
            ++it;
        }
    }
}

constexpr u32 kSeRegistryKey = 4, kSeKernelObject = 6, kSeWindowObject = 7,
              kSeRegistryWow6432Key = 12, kSeRegistryWow6464Key = 13;

/// The object a handle names.
struct ObjectRef {
    ObjectSecurityStore::Key key;
    HandleType type{HandleType::Invalid};
    std::shared_ptr<const void> owner;   ///< see ObjectSecurityStore::Entry
    u64 identity{0};
};

[[nodiscard]] u64 object_identity(const HandleTable& handles, Handle h, HandleType type);

/// The object a handle names, as the store's key. Handle-table objects key
/// on the object; objects that live outside the table key on what they are:
///  - a process on its id and a thread on its thread, so that a real handle
///    and GetCurrentProcess() / GetCurrentThread() reach the same object;
///  - a token on the token object its handles share;
///  - SE_WINDOW_OBJECT handles (HWINSTA / HDESK / HWND belong to user32,
///    whose tables advapi32 cannot see: accepted unvalidated) and the
///    predefined HKEY_* roots on the handle value and the SE_OBJECT_TYPE.
/// False: the handle names no object (ERROR_INVALID_HANDLE).
[[nodiscard]] bool resolve_object(SecurityStubs& stubs, Handle handle, u32 object_type,
                                  ObjectRef& ref) {
    const HandleTable& handles = stubs.handle_table();
    ref.type = handles.get_type(handle);
    if (ref.type == HandleType::Invalid && object_type == kSeKernelObject) {
        if (handle == 0xFFFFFFFFu) ref.type = HandleType::Process;
        if (handle == 0xFFFFFFFEu) ref.type = HandleType::Thread;
    }
    auto outside = [&](u64 id, u64 kind) {
        ref.key = {&handles, reinterpret_cast<const void*>(static_cast<uintptr_t>(id ^ (kind << 56))),
                   HandleType::Invalid};
        return true;
    };
    constexpr u64 kProcessKind = 0x21, kThreadKind = 0x22;
    switch (ref.type) {
        case HandleType::Process: {
            pid_t pid = ::getpid();
            if (handle != 0xFFFFFFFFu) {
                const auto* process = handles.get_as<ipc::ProcessObject>(handle, ref.type);
                pid = process != nullptr ? process->pid : 0;
            }
            if (pid > 0) return outside(static_cast<u64>(pid), kProcessKind);
            break;
        }
        case HandleType::Thread:
            return outside(stubs.thread_object_key(handle), kThreadKind);
        case HandleType::Token:
            ref.owner = stubs.token_object(handle);
            ref.key = {&handles, ref.owner.get(), ref.type};
            return ref.owner != nullptr;
        case HandleType::Invalid: {
            const bool registry = object_type == kSeRegistryKey ||
                                  object_type == kSeRegistryWow6432Key ||
                                  object_type == kSeRegistryWow6464Key;
            if (object_type == kSeWindowObject) return outside(handle, object_type);
            if (registry && handle >= 0x80000000u && handle <= 0x80000007u) {
                ref.type = HandleType::Registry;
                return outside(handle, object_type);
            }
            return false;
        }
        default:
            break;
    }
    ref.key = {&handles, handles.get(handle), ref.type};
    ref.identity = object_identity(handles, handle, ref.type);
    return true;
}

/// The security a kernel32 synchronisation object or section captured at
/// creation (owner + DACL; what OpenEvent/OpenMutex/OpenSemaphore check), or
/// null.
[[nodiscard]] object_access::Descriptor* sync_descriptor(const HandleTable& handles, Handle h,
                                                          HandleType type) {
    switch (type) {
        case HandleType::Event:
            if (auto* e = handles.get_as<SyncEvent>(h, type)) return &e->security;
            return nullptr;
        case HandleType::Mutex:
            if (auto* x = handles.get_as<SyncMutex>(h, type)) return &x->security;
            return nullptr;
        case HandleType::Semaphore:
            if (auto* x = handles.get_as<SyncSemaphore>(h, type)) return &x->security;
            return nullptr;
        case HandleType::FileMapping:
            if (auto* x = handles.get_as<FileMappingObject>(h, type)) return &x->security;
            return nullptr;
        default:   // jobs: adopt()
            return nullptr;
    }
}

/// What distinguishes a kernel32 synchronisation object from a later one
/// allocated at the same address (its ntsync object id / shared block), so a
/// stored descriptor never outlives the object it was set on.
[[nodiscard]] u64 object_identity(const HandleTable& handles, Handle h, HandleType type) {
    switch (type) {
        case HandleType::Event:
            if (auto* e = handles.get_as<SyncEvent>(h, type)) {
                return e->nt_id ^ (static_cast<u64>(reinterpret_cast<uintptr_t>(e->shared.get())) * 31u);
            }
            return 0;
        case HandleType::Mutex:
            if (auto* x = handles.get_as<SyncMutex>(h, type)) {
                return x->nt_id ^ (static_cast<u64>(reinterpret_cast<uintptr_t>(x->shared.get())) * 31u);
            }
            return 0;
        case HandleType::Semaphore:
            if (auto* x = handles.get_as<SyncSemaphore>(h, type)) {
                return x->nt_id ^ (static_cast<u64>(reinterpret_cast<uintptr_t>(x->shared.get())) * 31u);
            }
            return 0;
        default:
            return 0;
    }
}

/// Owner and DACL from an object's captured descriptor, when it has one
/// (an owner is recorded whenever kernel32 captured security at creation).
void overlay_captured(named_sd::Parts& parts, const object_access::Descriptor* captured) {
    if (captured == nullptr || captured->owner.empty()) return;
    parts.owner = captured->owner;
    parts.dacl_present = true;
    parts.dacl_null = !captured->dacl.has_value();
    parts.dacl.clear();
    if (captured->dacl) {
        u8 revision = 2;
        if (named_sd::parse_acl(*captured->dacl, revision, parts.dacl)) parts.dacl_revision = revision;
    }
}

/// True for an object of a type that has a descriptor only when it is named
/// or created with one, created without either (kernel_object_security_probe
/// *_unnamed, duplicate_handle_access_probe denied[*]). Handles to completion
/// ports are always such: Win32 can neither name one nor give it a descriptor.
[[nodiscard]] bool without_security(const HandleTable& handles, Handle h, HandleType type) {
    switch (type) {
        case HandleType::Event:
            if (const auto* e = handles.get_as<SyncEvent>(h, type)) return e->name.empty() && !e->security.supplied;
            return false;
        case HandleType::Mutex:
            if (const auto* x = handles.get_as<SyncMutex>(h, type)) return x->name.empty() && !x->security.supplied;
            return false;
        case HandleType::Semaphore:
            if (const auto* x = handles.get_as<SyncSemaphore>(h, type)) return x->name.empty() && !x->security.supplied;
            return false;
        case HandleType::FileMapping:
            if (const auto* x = handles.get_as<FileMappingObject>(h, type)) return x->name.empty() && !x->security.supplied;
            return false;
        case HandleType::IoCompletionPort:
            return true;
        default:
            return false;
    }
}

/// A SYSTEM_MANDATORY_LABEL_ACE for integrity level `rid`.
[[nodiscard]] std::vector<u8> label_ace(u32 rid, u32 policy) {
    std::vector<u8> ace{0x11, 0, 20, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 16, 0, 0, 0, 0};
    std::memcpy(ace.data() + 4, &policy, 4);
    std::memcpy(ace.data() + 16, &rid, 4);
    return ace;
}

/// An object type's GENERIC_MAPPING; GenericAll is every right it has.
struct TypeRights {
    u32 read, write, execute, all;
};

/// kernel_object_security_probe generic_*. Waitable timers are Event handles
/// here and share the event's row. Zero: not measured, stored as given.
[[nodiscard]] TypeRights rights_of(HandleType type) {
    switch (type) {
        case HandleType::Event:
        case HandleType::Semaphore: return {0x00020001u, 0x00020002u, 0x00120000u, 0x001F0003u};
        case HandleType::IoCompletionPort: return {0x00020001u, 0x00020002u, 0x00120000u, 0x001F0003u};
        case HandleType::Mutex: return {0x00020001u, 0x00020000u, 0x00120000u, 0x001F0001u};
        case HandleType::FileMapping: return {0x00020005u, 0x00020002u, 0x00020008u, 0x000F001Fu};
        case HandleType::Job: return {0x00020004u, 0x0002000Bu, 0x00120000u, 0x001F003Fu};
        case HandleType::Token: return {0x0002001Au, 0x000201E0u, 0x00020005u, 0x000F01FFu};
        case HandleType::Thread: return {0x00020048u, 0x00020437u, 0x00121800u, 0x001FFFFFu};
        case HandleType::Process: return {0x00020410u, 0x00020BEAu, 0x00121001u, 0x001FFFFFu};
        case HandleType::Pipe:
        case HandleType::Mailslot: return {0x00120089u, 0x00120116u, 0x001200A0u, 0x001F01FFu};
        default: return {0, 0, 0, 0};
    }
}

void map_generic(std::vector<std::vector<u8>>& aces, HandleType type);

/// ACCESS_ALLOWED_ACE without inheritance flags.
[[nodiscard]] std::vector<u8> allowed_ace(const std::vector<u8>& sid, u32 mask) {
    std::vector<u8> ace(8 + sid.size(), 0);
    ace[2] = static_cast<u8>(ace.size());
    std::memcpy(ace.data() + 4, &mask, 4);
    std::memcpy(ace.data() + 8, sid.data(), sid.size());
    return ace;
}

/// The descriptor an object has before anyone sets one: owned by the
/// caller's user and primary group, with the token's default DACL.
/// Objects of the types that always have a descriptor carry the label of
/// their creator (process_label, thread_label: no write up, no read up;
/// token_label, job_unnamed_label: no write up); the others read back
/// SE_SACL_AUTO_INHERITED without a SACL (event_label).
[[nodiscard]] named_sd::Parts default_parts(const SecurityStubs& stubs, HandleType type) {
    constexpr u32 kNoWriteUp = 1, kNoReadUp = 2;
    named_sd::Parts p;
    switch (type) {
        case HandleType::Process:
        case HandleType::Thread:
            p.sacl_present = true;
            p.sacl.push_back(label_ace(stubs.startup_integrity_rid(), kNoWriteUp | kNoReadUp));
            p.control |= named_sd::kSeSaclAutoInherited;
            break;
        case HandleType::Token:
        case HandleType::Job:
            p.sacl_present = true;
            p.sacl.push_back(label_ace(stubs.startup_integrity_rid(), kNoWriteUp));
            p.control |= named_sd::kSeSaclAutoInherited;
            break;
        case HandleType::Event:
        case HandleType::Mutex:
        case HandleType::Semaphore:
        case HandleType::FileMapping:
            p.control |= named_sd::kSeSaclAutoInherited;
            break;
        default:
            break;
    }
    p.owner = SecurityStubs::synthetic_sid();
    p.group = {1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x21, 0x02, 0, 0};   // BUILTIN\Users
    p.dacl_present = true;
    u8 revision = 2;
    if (rights_of(type).all != 0 && type != HandleType::Pipe && type != HandleType::Mailslot) {
        // The creator's TokenDefaultDacl, as Windows makes it at logon and
        // maps it for the type (process_ogd, token_ogd): the owner and SYSTEM
        // everything, the logon session read and execute.
        const std::vector<u8> system{1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
        const std::vector<u8> logon{1, 3, 0, 0, 0, 0, 0, 5, 5, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
        p.dacl = {allowed_ace(p.owner, 0x10000000u), allowed_ace(system, 0x10000000u),
                  allowed_ace(logon, 0xA0000000u)};
        map_generic(p.dacl, type);
    } else {
        (void)named_sd::parse_acl(make_default_grant_dacl_bytes(), revision, p.dacl);
    }
    p.dacl_revision = revision;
    return p;
}

/// Map GENERIC_* in each ACE through the object type's GENERIC_MAPPING and
/// drop the rights the type does not have (token_after_dacl loses
/// SYNCHRONIZE, mutex_named_after_dacl loses 0x2).
void map_generic(std::vector<std::vector<u8>>& aces, HandleType type) {
    const TypeRights rights = rights_of(type);
    if (rights.all == 0) return;
    for (auto& ace : aces) {
        if (ace.size() < 8) continue;
        u32 mask = 0;
        std::memcpy(&mask, ace.data() + 4, 4);
        u32 mapped = mask & (rights.all | kAccessSystemSecurity);
        if (mask & 0x80000000u) mapped |= rights.read;
        if (mask & 0x40000000u) mapped |= rights.write;
        if (mask & 0x20000000u) mapped |= rights.execute;
        if (mask & 0x10000000u) mapped |= rights.all;
        std::memcpy(ace.data() + 4, &mapped, 4);
    }
}

/// Check the label ACEs of a SACL the caller sets, dropping those with
/// unknown policy bits (label_above_caller, label_sid_not_label,
/// label_mask_ff). ERROR_INVALID_LABEL or ERROR_SUCCESS.
[[nodiscard]] u32 take_labels(SecurityStubs& stubs, std::vector<std::vector<u8>>& aces) {
    constexpr u64 kSeRelabelPrivilege = 32;
    constexpr u8 kLabelAuthority[6] = {0, 0, 0, 0, 0, 16};
    u32 highest = 0;
    for (auto it = aces.begin(); it != aces.end();) {
        const std::vector<u8>& ace = *it;
        if ((*it)[0] != 0x11) {
            ++it;
            continue;
        }
        if (ace.size() < 20 || ace[8] != 1 || ace[9] != 1 ||
            std::memcmp(ace.data() + 10, kLabelAuthority, 6) != 0) {
            return kErrorInvalidLabel;
        }
        u32 policy = 0, rid = 0;
        std::memcpy(&policy, ace.data() + 4, 4);
        std::memcpy(&rid, ace.data() + 16, 4);
        highest = std::max(highest, rid);
        it = (policy & ~7u) != 0 ? aces.erase(it) : it + 1;
    }
    if (highest == 0) return error_codes::ERROR_SUCCESS;
    bool impersonating = false;
    const SecurityStubs::TokenIdentity caller = stubs.effective_identity(impersonating);
    if (highest <= caller.integrity_rid) return error_codes::ERROR_SUCCESS;
    for (const auto& privilege : caller.privileges) {
        if (privilege.luid == kSeRelabelPrivilege && (privilege.attributes & 0x2u) != 0) {
            return error_codes::ERROR_SUCCESS;
        }
    }
    return kErrorInvalidLabel;
}

/// A handle's granted access, with the table's "everything" standing for the
/// object's all-access mask (which never includes ACCESS_SYSTEM_SECURITY).
/// Objects outside the table (pseudo handles: PROCESS/THREAD_ALL_ACCESS)
/// get the same all-access mask.
[[nodiscard]] u32 handle_access(const HandleTable& handles, Handle h) {
    const HandleType type = handles.get_type(h);
    if (type == HandleType::Invalid) return 0x00FFFFFFu;
    const u32 access = handles.get_access(h);
    if (access == HandleAccess::All) return 0x00FFFFFFu;
    // A file-object handle keeps the GENERIC_* bits CreateFile was given;
    // the object manager grants them mapped (FILE_GENERIC_READ carries
    // READ_CONTROL), as NtQueryObject reports them.
    if (type == HandleType::File || type == HandleType::Pipe ||
        type == HandleType::Mailslot || type == HandleType::ConsoleInput ||
        type == HandleType::ConsoleOutput) {
        return object_access::file_granted_access(access, HandleAccess::All);
    }
    return access;
}

/// How Get/SetSecurityInfo reach a registry key's descriptor, if at all.
enum class RegistryRoute { None, Key, KernelObject, InvalidType };

/// The route for (handle, object_type), and the key's object name in `object`.
/// SE_REGISTRY_* accept the predefined roots too; SE_KERNEL_OBJECT only
/// handles the table holds.
[[nodiscard]] RegistryRoute registry_route(SecurityStubs& stubs, u64 raw_handle, u32 object_type,
                                           capsule::Registry::KeyPath& object) {
    RegistryThunks* registry = stubs.registry();
    if (registry == nullptr || stubs.key_security() == nullptr) return RegistryRoute::None;
    const bool registry_type = object_type == kSeRegistryKey ||
                               object_type == kSeRegistryWow6432Key ||
                               object_type == kSeRegistryWow6464Key;
    if (!registry_type && object_type != kSeKernelObject) return RegistryRoute::None;
    if (object_type == kSeKernelObject &&
        stubs.handle_table().get_type(static_cast<Handle>(raw_handle)) != HandleType::Registry) {
        return RegistryRoute::None;
    }
    auto name = registry->physical_key_path(raw_handle);
    if (!name.has_value()) return RegistryRoute::None;
    object = std::move(*name);
    if (object_type == kSeKernelObject) return RegistryRoute::KernelObject;
    return object_type == kSeRegistryKey ? RegistryRoute::Key : RegistryRoute::InvalidType;
}

/// The handle's granted access; a registry key handle's with its generic
/// rights mapped through the key GENERIC_MAPPING.
[[nodiscard]] u32 granted_access(SecurityStubs& stubs, u64 raw_handle, RegistryRoute route) {
    if (route == RegistryRoute::KernelObject) {
        return stubs.registry()->key_handle_access(raw_handle).value_or(0);
    }
    return handle_access(stubs.handle_table(), static_cast<Handle>(raw_handle));
}

/// Access needed to read / write the components `info` names.
[[nodiscard]] u32 read_access_needed(u32 info) {
    u32 need = 0;
    if ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl | named_sd::kLabel)) != 0) {
        need |= kReadControl;
    }
    if ((info & named_sd::kSacl) != 0) need |= kAccessSystemSecurity;
    return need;
}
[[nodiscard]] u32 write_access_needed(u32 info) {
    u32 need = 0;
    if ((info & named_sd::kDacl) != 0) need |= kWriteDac;
    if ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kLabel)) != 0) need |= kWriteOwner;
    if ((info & named_sd::kSacl) != 0) need |= kAccessSystemSecurity;
    return need;
}

constexpr u32 kSeFileObject = 1;

/// The guest path of a file or directory handle, when `handle` is one and
/// `object_type` reaches the file's own descriptor (SE_FILE_OBJECT, or
/// SE_KERNEL_OBJECT, which is NtQuery/NtSetSecurityObject on the handle).
[[nodiscard]] std::optional<std::string> file_object_path(SecurityStubs& stubs, Handle handle,
                                                          u32 object_type) {
    if (object_type != kSeFileObject && object_type != kSeKernelObject) return std::nullopt;
    if (stubs.files() == nullptr || stubs.vfs() == nullptr) return std::nullopt;
    if (stubs.handle_table().get_type(handle) != HandleType::File) return std::nullopt;
    std::string path = stubs.files()->path_for_handle(handle);
    if (path.empty()) return std::nullopt;
    return path;
}

/// What was set on `ref`, or its defaults. The store's lock must be held.
[[nodiscard]] named_sd::Parts current_parts_locked(ObjectSecurityStore& s, SecurityStubs& stubs,
                                                   Handle handle, const ObjectRef& ref) {
    const HandleTable& handles = stubs.handle_table();
    sweep_locked(s, handles);
    auto it = s.by_object.find(ref.key);
    if (it != s.by_object.end() && it->second.identity != ref.identity) {
        s.by_object.erase(it);
        it = s.by_object.end();
    }
    named_sd::Parts parts = it != s.by_object.end() ? it->second.parts
                                                    : default_parts(stubs, ref.type);
    overlay_captured(parts, sync_descriptor(handles, handle, ref.type));
    return parts;
}

/// The descriptor of an object that is neither a file nor reached by its
/// registry name, after the handle's access was checked. Win32 error.
[[nodiscard]] u32 read_object(SecurityStubs& stubs, u64 raw_handle, u32 object_type, u32 info,
                              RegistryRoute route, const capsule::Registry::KeyPath& registry_object,
                              named_sd::Parts& parts) {
    const Handle handle = static_cast<Handle>(raw_handle);
    ObjectRef ref;
    if (route == RegistryRoute::None && !resolve_object(stubs, handle, object_type, ref)) {
        return error_codes::ERROR_INVALID_HANDLE;
    }
    const u32 need = read_access_needed(info);
    if ((granted_access(stubs, raw_handle, route) & need) != need) {
        // reg_handle_security_probe open_setvalue_kobj_get.
        return error_codes::ERROR_ACCESS_DENIED;
    }
    if (route == RegistryRoute::KernelObject) {
        return stubs.key_security()->effective(registry_object, parts)
            ? error_codes::ERROR_SUCCESS
            : error_codes::ERROR_INVALID_HANDLE;
    }
    if (without_security(stubs.handle_table(), handle, ref.type)) return error_codes::ERROR_SUCCESS;
    ObjectSecurityStore& s = store();
    std::lock_guard lock(s.mutex);
    parts = current_parts_locked(s, stubs, handle, ref);
    return error_codes::ERROR_SUCCESS;
}

/// Replace the selected components of an object's own descriptor. The
/// control bits come from `in.control` (NtSetSecurityObject) or from the
/// PROTECTED_ / UNPROTECTED_ bits of `info` (aclapi).
void write_object(SecurityStubs& stubs, Handle handle, const ObjectRef& ref, u32 info,
                  const named_sd::Parts& in, bool control_from_descriptor) {
    ObjectSecurityStore& s = store();
    std::lock_guard lock(s.mutex);
    named_sd::Parts cur = current_parts_locked(s, stubs, handle, ref);
    auto take_control = [&](u16 bits) {
        cur.control = static_cast<u16>((cur.control & ~bits) | (in.control & bits));
    };
    if ((info & named_sd::kOwner) != 0) cur.owner = in.owner;
    if ((info & named_sd::kGroup) != 0) cur.group = in.group;
    if ((info & named_sd::kDacl) != 0) {
        cur.dacl_present = true;
        cur.dacl_null = in.dacl_null;
        cur.dacl_revision = in.dacl_revision;
        cur.dacl = in.dacl;
        if (control_from_descriptor) {
            take_control(named_sd::kSeDaclProtected | named_sd::kSeDaclAutoInherited);
        } else if ((info & named_sd::kProtectedDacl) != 0) {
            cur.control |= named_sd::kSeDaclProtected;
        } else if ((info & named_sd::kUnprotectedDacl) != 0) {
            cur.control = static_cast<u16>(cur.control & ~named_sd::kSeDaclProtected);
        }
    }
    if ((info & named_sd::kSaclClasses) != 0) {
        std::vector<std::vector<u8>> keep;
        for (const auto& a : cur.sacl) {
            if ((info & named_sd::sacl_class_of(a[0])) == 0) keep.push_back(a);
        }
        for (const auto& a : in.sacl) {
            if ((info & named_sd::sacl_class_of(a[0])) != 0) keep.push_back(a);
        }
        cur.sacl = std::move(keep);
        cur.sacl_present = true;
        cur.sacl_revision = in.sacl_revision;
        if (control_from_descriptor) {
            take_control(named_sd::kSeSaclProtected | named_sd::kSeSaclAutoInherited);
            if ((info & named_sd::kSacl) != 0) cur.sacl_null = in.sacl_null && cur.sacl.empty();
        } else {
            cur.control = static_cast<u16>(cur.control & ~named_sd::kSeSaclAutoInherited);
            if ((info & named_sd::kSacl) != 0) {
                cur.sacl_null = in.sacl_null;
                if ((info & named_sd::kProtectedSacl) != 0) {
                    cur.control |= named_sd::kSeSaclProtected;
                } else if ((info & named_sd::kUnprotectedSacl) != 0) {
                    cur.control = static_cast<u16>(cur.control & ~named_sd::kSeSaclProtected);
                }
            }
        }
    }
    // The new owner / DACL is what later opens of the object are checked
    // against (kernel32 authorize_object), not just what Get reports.
    object_access::Descriptor* captured = sync_descriptor(stubs.handle_table(), handle, ref.type);
    if (captured != nullptr && (info & (named_sd::kOwner | named_sd::kDacl)) != 0) {
        captured->owner = cur.owner;
        if (cur.dacl_null) captured->dacl.reset();
        else captured->dacl = named_sd::build_acl(cur.dacl_revision, cur.dacl);
    }
    s.by_object[ref.key] = ObjectSecurityStore::Entry{std::move(cur), ref.identity, ref.owner,
                                                      ref.owner != nullptr};
}

/// Whether the caller's token may make `owner` the owner of an object.
[[nodiscard]] bool may_assign_owner(const named_sd::Principal& who, const std::vector<u8>& owner) {
    return owner == who.user || who.has_restore_privilege ||
           std::find(who.owner_groups.begin(), who.owner_groups.end(), owner) !=
               who.owner_groups.end();
}

// DWORD GetSecurityInfo(HANDLE, SE_OBJECT_TYPE, SECURITY_INFORMATION,
//   PSID*, PSID*, PACL*, PACL*, PSECURITY_DESCRIPTOR*) -- stdcall 32.
void advapi32_GetSecurityInfo(Marshaler& m, SecurityStubs& stubs) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info = m.arg32(2);
    const GuestAddr owner_out = m.arg_ptr(3);
    const GuestAddr group_out = m.arg_ptr(4);
    const GuestAddr dacl_out = m.arg_ptr(5);
    const GuestAddr sacl_out = m.arg_ptr(6);
    const GuestAddr sd_out = m.arg_ptr(7);
    HandleTable& handles = stubs.handle_table();
    if (handle == 0) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    named_sd::Parts parts;
    bool own_object = false;   // the descriptor is neither a file's nor a key's
    capsule::Registry::KeyPath registry_object;
    const RegistryRoute route = registry_route(stubs, m.arg(0), m.arg32(1), registry_object);
    if (route == RegistryRoute::InvalidType) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);   // *_wow32_get
        return;
    }
    const auto file_path = file_object_path(stubs, handle, m.arg32(1));
    if (file_path.has_value()) {
        // The file's descriptor, checked against the handle like
        // NtQuerySecurityObject (file_security_probe gsi_dd_sacl,
        // gsi_dd_noaccess: ERROR_ACCESS_DENIED).
        const u32 need = file_security::query_access_needed(info);
        if ((handle_access(handles, handle) & need) != need) {
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
            m.set_return(error_codes::ERROR_ACCESS_DENIED);
            return;
        }
        if (const u32 e = named_sd::effective_file_sd(*stubs.vfs(), *file_path,
                                                      stubs.principal(), parts);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
    } else if (route == RegistryRoute::Key) {
        // aclapi reopens the key itself; reading the SACL needs
        // SE_SECURITY_NAME held, as for GetNamedSecurityInfoW.
        if ((info & named_sd::kSacl) != 0 && !stubs.principal().has_security_privilege) {
            m.set_return(1314u /*ERROR_PRIVILEGE_NOT_HELD*/);
            return;
        }
        if (const u32 e = stubs.key_security()->check_by_name(registry_object, info, false);
            e != error_codes::ERROR_SUCCESS) {
            m.set_return(e);
            return;
        }
        if (!stubs.key_security()->effective(registry_object, parts)) {
            m.set_return(error_codes::ERROR_INVALID_HANDLE);
            return;
        }
    } else {
        if (const u32 e = read_object(stubs, m.arg(0), m.arg32(1), info, route, registry_object,
                                      parts);
            e != error_codes::ERROR_SUCCESS) {
            set_last_error(e);
            m.set_return(e);
            return;
        }
        own_object = route == RegistryRoute::None;
    }
    const std::vector<u8> sd = named_sd::build_sd(parts, info, own_object);
    const GuestAddr block = stubs.alloc_local_memory(static_cast<u32>(sd.size()));
    if (block == 0) {
        m.set_return(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return;
    }
    (void)m.memory().write_bytes(block, sd.data(), sd.size());
    auto component = [&](usize field) -> GuestAddr {
        u32 off = 0;
        std::memcpy(&off, sd.data() + field, 4);
        return off == 0 ? 0 : block + off;
    };
    // Only the requested components are written (probe gsi_event_dacl:
    // owner/group/SACL out-parameters keep their values).
    if (owner_out != 0 && (info & named_sd::kOwner) != 0) (void)m.write_ptr(owner_out, component(4));
    if (group_out != 0 && (info & named_sd::kGroup) != 0) (void)m.write_ptr(group_out, component(8));
    if (dacl_out != 0 && (info & named_sd::kDacl) != 0) (void)m.write_ptr(dacl_out, component(16));
    if (sacl_out != 0 && (info & named_sd::kSaclClasses) != 0) {
        (void)m.write_ptr(sacl_out, component(12));
    }
    if (sd_out != 0) (void)m.write_ptr(sd_out, block);
    // SE_REGISTRY_KEY leaves the last error alone (create_write_wow32_new_get).
    if (route != RegistryRoute::Key) set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
    m.set_return(error_codes::ERROR_SUCCESS);
}

// DWORD SetSecurityInfo(HANDLE, SE_OBJECT_TYPE, SECURITY_INFORMATION,
//   PSID, PSID, PACL, PACL) -- stdcall 28.
void advapi32_SetSecurityInfo(Marshaler& m, SecurityStubs& stubs) {
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 info = m.arg32(2);
    const GuestAddr owner = m.arg_ptr(3);
    const GuestAddr group = m.arg_ptr(4);
    const GuestAddr dacl = m.arg_ptr(5);
    const GuestAddr sacl = m.arg_ptr(6);
    HandleTable& handles = stubs.handle_table();
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(err);
    };
    if (handle == 0) {
        m.set_return(error_codes::ERROR_INVALID_HANDLE);
        return;
    }
    if (const auto file_path = file_object_path(stubs, handle, m.arg32(1))) {
        // SE_FILE_OBJECT: aclapi on the file (merge, re-inherit, propagate:
        // file_security_probe ssi_dd, ssi_ddf_r); SE_KERNEL_OBJECT:
        // NtSetSecurityObject (stored as given, nothing propagates). Both
        // check the handle's access first.
        const u32 need = file_security::set_access_needed(named_sd::expand_info(info));
        if ((handle_access(handles, handle) & need) != need) {
            return fail(error_codes::ERROR_ACCESS_DENIED);
        }
        named_sd::Parts in;
        auto read_sid = [&m](GuestAddr at, std::vector<u8>& out) -> bool {
            if (at == 0 || SecurityStubs::is_valid_sid(m, at) == 0) return false;
            out.resize(SecurityStubs::get_length_sid(m, at));
            return m.memory().read_bytes(at, out.data(), out.size()).is_ok();
        };
        if ((info & named_sd::kOwner) != 0 && !read_sid(owner, in.owner)) {
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
        if ((info & named_sd::kGroup) != 0 && !read_sid(group, in.group)) {
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
        if ((info & named_sd::kDacl) != 0) {
            in.dacl_present = true;
            in.dacl_null = dacl == 0;
            if (dacl != 0) {
                if (const u32 e = file_security::read_aclapi_acl(m, dacl, in.dacl_revision, in.dacl);
                    e != error_codes::ERROR_SUCCESS) {
                    return fail(e);
                }
            }
        }
        if ((info & named_sd::kSaclClasses) != 0) {
            in.sacl_present = true;
            in.sacl_null = sacl == 0;
            if (sacl != 0) {
                if (const u32 e = file_security::read_aclapi_acl(m, sacl, in.sacl_revision, in.sacl);
                    e != error_codes::ERROR_SUCCESS) {
                    return fail(e);
                }
            }
        }
        const named_sd::Principal who = stubs.principal();
        const u32 e = m.arg32(1) == kSeFileObject
            ? named_sd::set_file_sd(*stubs.vfs(), *file_path, info, in, who)
            : named_sd::set_object_file_sd(*stubs.vfs(), *file_path, info, in, who);
        if (e != error_codes::ERROR_SUCCESS) return fail(e);
        m.set_return(error_codes::ERROR_SUCCESS);
        return;
    }
    capsule::Registry::KeyPath registry_object;
    const RegistryRoute route = registry_route(stubs, m.arg(0), m.arg32(1), registry_object);
    if (route == RegistryRoute::InvalidType) {
        m.set_return(error_codes::ERROR_INVALID_PARAMETER);   // *_wow32_set
        return;
    }
    ObjectRef ref;
    if (route == RegistryRoute::None && !resolve_object(stubs, handle, m.arg32(1), ref)) {
        return fail(error_codes::ERROR_INVALID_HANDLE);
    }
    // SE_REGISTRY_KEY reopens the key by name: the handle's access does
    // not matter (create_write_wow32_new_set, open_setvalue_set).
    if (route != RegistryRoute::Key) {
        const u32 need = write_access_needed(info);
        if ((granted_access(stubs, m.arg(0), route) & need) != need) {
            return fail(error_codes::ERROR_ACCESS_DENIED);   // open_write_kobj_set
        }
    }
    if ((info & (named_sd::kOwner | named_sd::kGroup | named_sd::kDacl |
                 named_sd::kSaclClasses)) == 0) {
        m.set_return(error_codes::ERROR_SUCCESS);   // probe ssi_event_zero_info
        return;
    }
    if (route == RegistryRoute::None && without_security(handles, handle, ref.type)) {
        return fail(kErrorNoSecurityOnObject);
    }

    auto read_sid = [&m](GuestAddr at, std::vector<u8>& out) -> bool {
        if (at == 0 || SecurityStubs::is_valid_sid(m, at) == 0) return false;
        out.resize(SecurityStubs::get_length_sid(m, at));
        return m.memory().read_bytes(at, out.data(), out.size()).is_ok();
    };
    auto read_acl = [&m](GuestAddr at, u8& revision, std::vector<std::vector<u8>>& aces) -> bool {
        const auto size = m.read_u16(at + 2);
        if (size.is_err() || size.value() < 8) return false;
        std::vector<u8> bytes(size.value());
        if (m.memory().read_bytes(at, bytes.data(), bytes.size()).is_err()) return false;
        return named_sd::parse_acl(bytes, revision, aces);
    };
    named_sd::Parts in;
    if ((info & named_sd::kOwner) != 0 && !read_sid(owner, in.owner)) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if ((info & named_sd::kGroup) != 0 && !read_sid(group, in.group)) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if ((info & named_sd::kDacl) != 0) {
        in.dacl_present = true;
        in.dacl_null = dacl == 0;
        if (dacl != 0 && !read_acl(dacl, in.dacl_revision, in.dacl)) {
            return fail(error_codes::ERROR_INVALID_ACL);
        }
        map_generic(in.dacl, ref.type);
    }
    if ((info & named_sd::kSaclClasses) != 0) {
        in.sacl_present = true;
        in.sacl_null = sacl == 0;
        if (sacl != 0 && !read_acl(sacl, in.sacl_revision, in.sacl)) {
            return fail(error_codes::ERROR_INVALID_ACL);
        }
    }
    if (route == RegistryRoute::Key) {
        // aclapi: merge, re-inherit from the parent, propagate to subkeys
        // (reg_default_security_probe after_aclapi_*).
        if (const u32 e = stubs.key_security()->set_aclapi(registry_object, info, in);
            e != error_codes::ERROR_SUCCESS) {
            return fail(e);
        }
        set_last_error(kErrorNoToken);   // create_write_wow32_new_set gle=1008
        m.set_return(error_codes::ERROR_SUCCESS);
        return;
    }
    if (route == RegistryRoute::KernelObject) {
        // NtSetSecurityObject on the key: the components replace the
        // stored ones, nothing is re-inherited or propagated.
        const named_sd::Principal who = stubs.principal();
        named_sd::Parts cur;
        if (!stubs.key_security()->effective(registry_object, cur)) {
            return fail(error_codes::ERROR_INVALID_HANDLE);
        }
        if (const u32 e = named_sd::merge_components(cur, named_sd::expand_info(info), in, who);
            e != error_codes::ERROR_SUCCESS) {
            return fail(e);
        }
        if (const u32 e = stubs.key_security()->store_low_level(registry_object, cur);
            e != error_codes::ERROR_SUCCESS) {
            return fail(e);
        }
        m.set_return(error_codes::ERROR_SUCCESS);
        return;
    }
    if ((info & named_sd::kSaclClasses) != 0) {
        if (const u32 e = take_labels(stubs, in.sacl); e != error_codes::ERROR_SUCCESS) {
            return fail(e);
        }
    }
    if ((info & named_sd::kOwner) != 0 && !may_assign_owner(stubs.principal(), in.owner)) {
        return fail(error_codes::ERROR_INVALID_OWNER);
    }
    write_object(stubs, handle, ref, info, in, false);
    m.set_return(error_codes::ERROR_SUCCESS);
}

constexpr ExportRow<SecurityStubs> kObjectSecurityExports[] = {
    row<SecurityStubs, advapi32_GetSecurityInfo>("GetSecurityInfo", 0, 32),
    row<SecurityStubs, advapi32_SetSecurityInfo>("SetSecurityInfo", 0, 28),
};

} // namespace

void add_object_security_exports(DllExports& exports, SecurityStubs& stubs) {
    append_rows(exports, kObjectSecurityExports, stubs);
}

} // namespace vitreo::winapi::advapi32

namespace vitreo::winapi::object_security {

u32 query(SecurityStubs& stubs, u64 raw_handle, u32 info, std::vector<u8>& sd) {
    const Handle handle = static_cast<Handle>(raw_handle);
    info = named_sd::expand_info(info);
    if (handle == NULL_HANDLE) return error_codes::ERROR_INVALID_HANDLE;
    named_sd::Parts parts;
    if (const auto file_path = file_object_path(stubs, handle, kSeKernelObject)) {
        const u32 need = file_security::query_access_needed(info);
        if ((handle_access(stubs.handle_table(), handle) & need) != need) {
            return error_codes::ERROR_ACCESS_DENIED;
        }
        const u32 e = named_sd::effective_file_sd(*stubs.vfs(), *file_path, stubs.principal(),
                                                  parts);
        if (e == error_codes::ERROR_SUCCESS) sd = named_sd::build_sd(parts, info);
        return e;
    }
    capsule::Registry::KeyPath registry_object;
    const RegistryRoute route = registry_route(stubs, raw_handle, kSeKernelObject, registry_object);
    const u32 e = read_object(stubs, raw_handle, kSeKernelObject, info, route, registry_object,
                              parts);
    if (e == error_codes::ERROR_SUCCESS) {
        sd = named_sd::build_sd(parts, info, route == RegistryRoute::None);
    }
    return e;
}

u32 set(Marshaler& m, SecurityStubs& stubs, u64 raw_handle, u32 info, GuestAddr sd) {
    constexpr u16 kSeDaclAutoInheritReq = 0x0100, kSeSaclAutoInheritReq = 0x0200;
    const HandleTable& handles = stubs.handle_table();
    const Handle handle = static_cast<Handle>(raw_handle);
    info = named_sd::expand_info(info);
    if (sd == 0) return error_codes::ERROR_NOACCESS;
    if (handle == NULL_HANDLE) return error_codes::ERROR_INVALID_HANDLE;

    const auto file_path = file_object_path(stubs, handle, kSeKernelObject);
    capsule::Registry::KeyPath registry_object;
    RegistryRoute route = RegistryRoute::None;
    ObjectRef ref;
    if (!file_path.has_value()) {
        route = registry_route(stubs, raw_handle, kSeKernelObject, registry_object);
        if (route == RegistryRoute::None && !resolve_object(stubs, handle, kSeKernelObject, ref)) {
            return error_codes::ERROR_INVALID_HANDLE;
        }
    }
    const u32 need = file_path.has_value() ? file_security::set_access_needed(info)
                                           : write_access_needed(info);
    if ((granted_access(stubs, raw_handle, route) & need) != need) {
        return error_codes::ERROR_ACCESS_DENIED;
    }

    const auto revision = m.read_u8(sd);
    const auto control = m.read_u16(sd + 2);
    if (revision.is_err() || control.is_err()) return error_codes::ERROR_NOACCESS;
    if (revision.value() != 1) return kErrorUnknownRevision;
    named_sd::Parts in;
    if (const u32 e = file_security::capture_descriptor(m, sd, in); e != error_codes::ERROR_SUCCESS) {
        return e;
    }
    if (((info & named_sd::kOwner) != 0 && in.owner.empty()) ||
        ((info & named_sd::kGroup) != 0 && in.group.empty())) {
        return kErrorInvalidSecurityDescr;
    }
    // A selected list the descriptor does not contain is set to none.
    if ((info & named_sd::kDacl) != 0 && !in.dacl_present) in.dacl_present = in.dacl_null = true;
    if ((info & named_sd::kSaclClasses) != 0 && !in.sacl_present) {
        in.sacl_present = in.sacl_null = true;
    }
    // The auto-inherited bits are taken only when the caller requests them
    // (sd_auto_inherited, sd_auto_inherited_noreq).
    if ((control.value() & kSeDaclAutoInheritReq) == 0) {
        in.control = static_cast<u16>(in.control & ~named_sd::kSeDaclAutoInherited);
    }
    if ((control.value() & kSeSaclAutoInheritReq) == 0) {
        in.control = static_cast<u16>(in.control & ~named_sd::kSeSaclAutoInherited);
    }

    if (file_path.has_value()) {
        const named_sd::Principal who = stubs.principal();
        const u32 e = named_sd::set_object_file_sd(*stubs.vfs(), *file_path, info, in, who);
        named_sd::Parts now;
        if (e == error_codes::ERROR_SUCCESS && (info & named_sd::kDacl) != 0 &&
            named_sd::effective_file_sd(*stubs.vfs(), *file_path, who, now) ==
                error_codes::ERROR_SUCCESS) {
            file_security::note_unenforced(*file_path, now, who);
        }
        return e;
    }
    if (route == RegistryRoute::KernelObject) {
        named_sd::Parts cur;
        if (!stubs.key_security()->effective(registry_object, cur)) {
            return error_codes::ERROR_INVALID_HANDLE;
        }
        if (const u32 e = named_sd::merge_components(cur, info, in, stubs.principal());
            e != error_codes::ERROR_SUCCESS) {
            return e;
        }
        return stubs.key_security()->store_low_level(registry_object, cur);
    }
    if (without_security(handles, handle, ref.type)) return kErrorNoSecurityOnObject;
    if ((info & named_sd::kSaclClasses) != 0) {
        if (const u32 e = take_labels(stubs, in.sacl); e != error_codes::ERROR_SUCCESS) return e;
    }
    if ((info & named_sd::kOwner) != 0 && !may_assign_owner(stubs.principal(), in.owner)) {
        return error_codes::ERROR_INVALID_OWNER;
    }
    if ((info & named_sd::kDacl) != 0) map_generic(in.dacl, ref.type);
    write_object(stubs, handle, ref, info, in, true);
    return error_codes::ERROR_SUCCESS;
}

namespace {

/// Files, pipes and the other objects of the I/O manager: a duplicate never
/// has more access than its source.
[[nodiscard]] bool is_file_object(HandleType type) {
    return type == HandleType::File || type == HandleType::Pipe || type == HandleType::Mailslot ||
           type == HandleType::HidDevice;
}

/// PROCESS_* and THREAD_* rights that carry another one with them
/// (process_implied_rights_probe: every combination).
[[nodiscard]] u32 with_implied_rights(HandleType type, u32 access) {
    if (type == HandleType::Process) {
        if (access & 0x0200u) access |= 0x2000u;   // SET_INFORMATION: SET_LIMITED_INFORMATION
        if (access & 0x0400u) access |= 0x1000u;   // QUERY_INFORMATION: QUERY_LIMITED_INFORMATION
        if ((access & 0x0028u) == 0x0028u) access |= 0x1000u;   // VM_OPERATION and VM_WRITE: the same
    } else if (type == HandleType::Thread) {
        if (access & 0x0002u) access |= 0x1000u;   // SUSPEND_RESUME: RESUME
        if (access & 0x0020u) access |= 0x0400u;   // SET_INFORMATION: SET_LIMITED_INFORMATION
        if (access & 0x0040u) access |= 0x0800u;   // QUERY_INFORMATION: QUERY_LIMITED_INFORMATION
    }
    return access;
}

/// The rights CreateFileMapping's handle gets for a page protection
/// (duplicate_handle_access_probe section[*]).
[[nodiscard]] u32 section_creation_rights(u32 protection) {
    switch (protection & 0xFFu) {
        case 0x04u: return 0x000F0007u;                 // PAGE_READWRITE
        case 0x20u: case 0x80u: return 0x000F000Du;     // PAGE_EXECUTE_READ / _WRITECOPY
        case 0x40u: return 0x000F000Fu;                 // PAGE_EXECUTE_READWRITE
        default: return 0x000F0005u;                    // PAGE_READONLY / PAGE_WRITECOPY
    }
}

[[nodiscard]] HandleType type_of(const HandleTable& handles, Handle handle) {
    if (handle == 0xFFFFFFFFu) return HandleType::Process;
    if (handle == 0xFFFFFFFEu) return HandleType::Thread;
    return handles.get_type(handle);
}

/// The descriptor of the object as an access check takes it.
[[nodiscard]] object_access::Descriptor access_descriptor(const named_sd::Parts& parts) {
    object_access::Descriptor sd;
    sd.owner = parts.owner;
    if (parts.dacl_present && !parts.dacl_null) {
        sd.dacl = named_sd::build_acl(parts.dacl_revision, parts.dacl);
    }
    for (const auto& ace : parts.sacl) {
        if (ace.size() < 20 || ace[0] != 0x11 || (ace[1] & sync_access::INHERIT_ONLY_ACE) != 0) continue;
        sd.has_label = true;
        std::memcpy(&sd.label_policy, ace.data() + 4, 4);
        std::memcpy(&sd.label_rid, ace.data() + 16, 4);
        break;
    }
    return sd;
}

void report_unknown_security(const char* what) {
    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!reported.test_and_set()) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!DuplicateHandle: %s\n", what);
    }
}

}  // namespace

u32 held_rights(const HandleTable& handles, Handle handle) {
    const HandleType type = type_of(handles, handle);
    const bool pseudo = handle == 0xFFFFFFFFu || handle == 0xFFFFFFFEu;
    const u32 access = pseudo ? HandleAccess::All : handles.get_access(handle);
    if (is_file_object(type) || type == HandleType::ConsoleInput || type == HandleType::ConsoleOutput) {
        return object_access::file_granted_access(access, HandleAccess::All);
    }
    if (access != HandleAccess::All) return with_implied_rights(type, access);
    if (type == HandleType::FileMapping) {
        const auto* section = handles.get_as<FileMappingObject>(handle, type);
        return section_creation_rights(section != nullptr ? section->protection : 0);
    }
    const u32 all = rights_of(type).all;
    return all != 0 ? all : access;
}

u32 duplicate_access(SecurityStubs* stubs, const HandleTable& handles, Handle source, u32 desired,
                     u32& granted) {
    constexpr u32 kReserved = 0x0CE00000u, kStandard = 0x001F0000u;
    const HandleType type = type_of(handles, source);
    const bool file = is_file_object(type);
    const TypeRights rights =
        file ? TypeRights{0x00120089u, 0x00120116u, 0x001200A0u, 0x001F01FFu} : rights_of(type);
    if (rights.all == 0) {   // not a handle, or a type the probe does not cover
        granted = desired;
        return error_codes::ERROR_SUCCESS;
    }
    granted = 0;
    if ((desired & kReserved) != 0) return error_codes::ERROR_ACCESS_DENIED;
    const u32 wanted =
        object_access::map_generic(desired & ~sync_access::MAXIMUM_ALLOWED, rights.all, rights.read,
                                   rights.write, rights.execute) &
        ((rights.all & 0xFFFFu) | kStandard | kAccessSystemSecurity);
    if ((wanted & ~held_rights(handles, source)) != 0) {
        if (file) return error_codes::ERROR_ACCESS_DENIED;
        if (stubs != nullptr && !without_security(handles, source, type)) {
            ObjectRef ref;
            if (!resolve_object(*stubs, source, kSeKernelObject, ref)) {
                return error_codes::ERROR_INVALID_HANDLE;
            }
            if (const auto* captured = sync_descriptor(handles, source, type);
                captured != nullptr && captured->unknown) {
                report_unknown_security("more access to a named object of another process, "
                                        "whose security descriptor is not shared");
                return error_codes::ERROR_ACCESS_DENIED;
            }
            object_access::Descriptor sd;
            {
                ObjectSecurityStore& s = store();
                std::lock_guard lock(s.mutex);
                named_sd::Parts parts = current_parts_locked(s, *stubs, source, ref);
                map_generic(parts.dacl, type);
                sd = access_descriptor(parts);
            }
            const object_access::Token token = stubs->effective_object_token();
            if ((wanted & kAccessSystemSecurity) != 0 && !token.security_privilege) {
                return 1314u /*ERROR_PRIVILEGE_NOT_HELD*/;
            }
            u32 checked = 0;
            switch (object_access::evaluate(sd, token, wanted, rights.all, rights.read, rights.write,
                                            rights.execute, checked)) {
                case object_access::Result::Granted: break;
                case object_access::Result::Denied: return error_codes::ERROR_ACCESS_DENIED;
                case object_access::Result::Invalid: return error_codes::ERROR_INVALID_ACL;
                case object_access::Result::Unsupported:
                    report_unknown_security("a caller below the object's integrity level, or a "
                                            "SACL or DACL ACE of another kind");
                    return error_codes::ERROR_NOT_SUPPORTED;
            }
        }
    }
    granted = with_implied_rights(type, wanted);
    return error_codes::ERROR_SUCCESS;
}

void adopt(SecurityStubs& stubs, Handle handle, const object_access::Descriptor& descriptor) {
    ObjectRef ref;
    if (!resolve_object(stubs, handle, kSeKernelObject, ref)) return;
    ObjectSecurityStore& s = store();
    std::lock_guard lock(s.mutex);
    if (s.by_object.contains(ref.key)) return;   // another handle to it is already known
    named_sd::Parts parts = default_parts(stubs, ref.type);
    overlay_captured(parts, &descriptor);
    map_generic(parts.dacl, ref.type);
    if (descriptor.has_label) {
        parts.sacl_present = true;
        parts.sacl = {label_ace(descriptor.label_rid, descriptor.label_policy)};
    }
    s.by_object[ref.key] =
        ObjectSecurityStore::Entry{std::move(parts), ref.identity, ref.owner, ref.owner != nullptr};
}

void forget_all(const HandleTable& handles) {
    ObjectSecurityStore& s = store();
    std::lock_guard lock(s.mutex);
    std::erase_if(s.by_object, [&handles](const auto& entry) {
        return std::get<0>(entry.first) == &handles;
    });
}

void forget(const void* object) {
    ObjectSecurityStore& s = store();
    std::lock_guard lock(s.mutex);
    std::erase_if(s.by_object, [object](const auto& entry) {
        return std::get<1>(entry.first) == object &&
               std::get<2>(entry.first) != HandleType::Invalid;
    });
}

}  // namespace vitreo::winapi::object_security
