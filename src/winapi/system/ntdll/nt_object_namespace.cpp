// SPDX-License-Identifier: LGPL-2.1-only

/// @file nt_object_namespace.cpp
/// @brief NtCreateDirectoryObject(Ex), NtOpenDirectoryObject,
///        NtQueryDirectoryObject, NtCreateSymbolicLinkObject,
///        NtOpenSymbolicLinkObject and NtQuerySymbolicLinkObject over the
///        namespace in object/object_namespace.hpp.
///
/// Measured rules (tools/oracle_probe/nt_namespace_probe.c, x64 / x86):
///  - a NULL ObjectAttributes is STATUS_INVALID_PARAMETER for an open; for
///    NtCreateDirectoryObject it (or an empty name) makes an unnamed
///    directory. The out handle is 0 after any failure.
///  - DesiredAccess 0 is STATUS_ACCESS_DENIED; GENERIC_READ on a directory
///    is 0x20003; MAXIMUM_ALLOWED grants what the directory allows.
///  - OBJ_PERMANENT needs SeCreatePermanentPrivilege (STATUS_PRIVILEGE_NOT_HELD);
///    OBJ_OPENLINK on NtOpenDirectoryObject of a link is
///    STATUS_INVALID_PARAMETER.
///  - creating through a RootDirectory handle does not need any right on
///    that handle; querying needs DIRECTORY_QUERY.
///  - NtQueryDirectoryObject returns OBJECT_DIRECTORY_INFORMATION entries
///    followed by an all-zero entry, then the strings (each NUL-terminated,
///    MaximumLength = Length + 2). ReturnSingleEntry with too small a buffer
///    is STATUS_BUFFER_TOO_SMALL with the size; a full listing that does not
///    fit returns what fits and STATUS_MORE_ENTRIES; past the end is
///    STATUS_NO_MORE_ENTRIES with *Context unchanged and *ReturnLength one
///    entry's size on x64 (0 through WOW64).
///  - NtQuerySymbolicLinkObject: *ReturnedLength is the target's size plus
///    the terminator; a MaximumLength below the target is
///    STATUS_BUFFER_TOO_SMALL with Length untouched.
/// None of them touches the thread's last error.

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/named_object_directory.hpp"
#include "winapi/system/ntdll/object/object_attributes.hpp"
#include "winapi/system/ntdll/object/object_namespace.hpp"

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusPrivilegeNotHeld = 0xC0000061u;
constexpr u32 kStatusObjectNameNotFound = 0xC0000034u;
constexpr u32 kStatusMoreEntries = 0x00000105u;
constexpr u32 kStatusNoMoreEntries = 0x8000001Au;
constexpr u32 kObjInherit = 0x00000002u;
constexpr u32 kObjPermanent = 0x00000010u;
constexpr u32 kObjOpenIf = 0x00000080u;
constexpr u32 kObjOpenLink = 0x00000100u;

struct Request {
    u64 root{0};
    u32 attributes{0};
    bool named{false};
    std::u16string name;
};

/// Read OBJECT_ATTRIBUTES and its name. @p oa 0 leaves the request unnamed.
u32 read_request(Marshaler& m, GuestAddr oa, Request& request) {
    if (oa == 0) return nt_status::STATUS_SUCCESS;
    const ObjectAttributesPolicy policy{};
    ObjectAttributes attributes;
    if (const u32 st = read_object_attributes(m, oa, policy, attributes);
        st != nt_status::STATUS_SUCCESS) {
        return st;
    }
    request.root = attributes.root;
    request.attributes = attributes.attributes;
    if (attributes.object_name != 0) {
        request.named = true;
        if (const u32 st = read_object_name(m, attributes.object_name, policy.fault_status,
                                            /*buffer_first=*/false, request.name);
            st != nt_status::STATUS_SUCCESS) {
            return st;
        }
    }
    return nt_status::STATUS_SUCCESS;
}

HandleTable* table(NtdllExtManager& mgr) { return mgr.handle_table(); }

/// The node a Directory / SymbolicLink handle names, or the status.
u32 node_for(NtdllExtManager& mgr, Handle h, HandleType want, u32 access,
             std::shared_ptr<NamespaceNode>& node) {
    HandleTable* handles = table(mgr);
    if (handles == nullptr) return nt_status::STATUS_INVALID_HANDLE;
    const HandleType type = handles->get_type(h);
    if (type == HandleType::Invalid) return nt_status::STATUS_INVALID_HANDLE;
    if (type != want) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    if ((handles->get_access(h) & access) != access) return nt_status::STATUS_ACCESS_DENIED;
    node = namespace_node_for_handle(*handles, h);
    return node == nullptr ? nt_status::STATUS_INVALID_HANDLE : nt_status::STATUS_SUCCESS;
}

u32 finish_open(Marshaler& m, NtdllExtManager& mgr, GuestAddr out,
                std::shared_ptr<NamespaceNode> node, u32 desired, u32 attributes) {
    u32 granted = 0;
    if (const u32 st = namespace_granted_access(namespace_is_directory(*node), desired,
                                                namespace_maximum_access(*node), granted);
        st != nt_status::STATUS_SUCCESS) {
        return st;
    }
    const Handle h = namespace_allocate_handle(*table(mgr), std::move(node), granted,
                                               (attributes & kObjInherit) != 0);
    if (h == NULL_HANDLE) return nt_status::STATUS_NO_MEMORY;
    (void)m.write_ptr(out, h);
    return nt_status::STATUS_SUCCESS;
}

/// NtCreateDirectoryObject / NtCreateSymbolicLinkObject.
u32 create_node(Marshaler& m, NtdllExtManager& mgr, bool link, GuestAddr target_string) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 desired = static_cast<u32>(m.arg(1));
    const GuestAddr oa = m.arg_ptr(2);
    if (out == 0 || m.write_ptr(out, 0).is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
    if (table(mgr) == nullptr) return nt_status::STATUS_NO_MEMORY;
    Request request;
    if (link && oa == 0) return nt_status::STATUS_INVALID_PARAMETER;
    if (const u32 st = read_request(m, oa, request); st != nt_status::STATUS_SUCCESS) return st;
    if ((request.attributes & kObjPermanent) != 0) return kStatusPrivilegeNotHeld;
    std::u16string target;
    if (link) {
        if (target_string == 0) return nt_status::STATUS_ACCESS_VIOLATION;
        if (const u32 st = read_object_name(m, target_string, nt_status::STATUS_ACCESS_VIOLATION,
                                            /*buffer_first=*/false, target);
            st != nt_status::STATUS_SUCCESS) {
            return st;
        }
    }
    if (!request.named && request.root != 0) return 0xC0000033u;  // name invalid
    std::shared_ptr<NamespaceNode> node;
    const u32 st = namespace_create(table(mgr), request.root, request.name, link, target,
                                    (request.attributes & kObjOpenIf) != 0, node);
    if (st != nt_status::STATUS_SUCCESS && st != 0x40000000u) return st;
    const u32 opened = finish_open(m, mgr, out, std::move(node), desired, request.attributes);
    return opened != nt_status::STATUS_SUCCESS ? opened : st;
}

// NTSTATUS NtCreateDirectoryObject(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES)
void ntdll_NtCreateDirectoryObject(Marshaler& m, NtdllExtManager& mgr) {
    m.set_return(create_node(m, mgr, false, 0));
}

// NTSTATUS NtCreateDirectoryObjectEx(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
//                                    HANDLE ShadowDirectoryHandle, ULONG Flags)
void ntdll_NtCreateDirectoryObjectEx(Marshaler& m, NtdllExtManager& mgr) {
    const Handle shadow = static_cast<Handle>(m.arg(3));
    if (shadow != NULL_HANDLE) {
        // A shadow directory makes lookups that miss fall through to it;
        // the namespace has no shadow lookups.
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ntdll!NtCreateDirectoryObjectEx: "
                                 "ShadowDirectoryHandle\n");
        }
        if (m.arg_ptr(0) != 0) (void)m.write_ptr(m.arg_ptr(0), 0);
        m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
        return;
    }
    m.set_return(create_node(m, mgr, false, 0));
}

// NTSTATUS NtCreateSymbolicLinkObject(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
//                                     PUNICODE_STRING LinkTarget)
void ntdll_NtCreateSymbolicLinkObject(Marshaler& m, NtdllExtManager& mgr) {
    m.set_return(create_node(m, mgr, true, m.arg_ptr(3)));
}

/// NtOpenDirectoryObject / NtOpenSymbolicLinkObject.
u32 open_node(Marshaler& m, NtdllExtManager& mgr, bool link) {
    const GuestAddr out = m.arg_ptr(0);
    const u32 desired = static_cast<u32>(m.arg(1));
    const GuestAddr oa = m.arg_ptr(2);
    if (out == 0 || m.write_ptr(out, 0).is_err()) return nt_status::STATUS_ACCESS_VIOLATION;
    if (oa == 0) return nt_status::STATUS_INVALID_PARAMETER;
    Request request;
    if (const u32 st = read_request(m, oa, request); st != nt_status::STATUS_SUCCESS) return st;
    if (!request.named) return request.root != 0 ? 0xC0000033u : 0xC000003Bu;
    const bool open_link = link || (request.attributes & kObjOpenLink) != 0;
    NamespaceLookup found;
    if (const u32 st = namespace_lookup(table(mgr), request.root, request.name, !open_link, found);
        st != nt_status::STATUS_SUCCESS) {
        VITREO_TRACE("[ntdll] NtOpen%sObject(root=0x%llx, '%s') -> 0x%x\n",
                     link ? "SymbolicLink" : "Directory",
                     static_cast<unsigned long long>(request.root),
                     std::string(request.name.begin(), request.name.end()).c_str(), st);
        return st;
    }
    if (found.node == nullptr) {
        VITREO_TRACE("[ntdll] NtOpen%sObject('%s') -> not found\n", link ? "SymbolicLink" : "Directory",
                     std::string(request.name.begin(), request.name.end()).c_str());
        if (found.parent != nullptr && named_object_exists(namespace_object_key(*found.parent, found.leaf))) {
            return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
        }
        return kStatusObjectNameNotFound;
    }
    if (namespace_is_directory(*found.node) == link) {
        // OBJ_OPENLINK on a directory open of a link ("open link as dir
        // openlink"); a directory opened as a link is the wrong type.
        return link ? nt_status::STATUS_OBJECT_TYPE_MISMATCH : nt_status::STATUS_INVALID_PARAMETER;
    }
    return finish_open(m, mgr, out, found.node, desired, request.attributes);
}

void ntdll_NtOpenDirectoryObject(Marshaler& m, NtdllExtManager& mgr) {
    m.set_return(open_node(m, mgr, false));
}

void ntdll_NtOpenSymbolicLinkObject(Marshaler& m, NtdllExtManager& mgr) {
    m.set_return(open_node(m, mgr, true));
}

// NTSTATUS NtQueryDirectoryObject(HANDLE, PVOID Buffer, ULONG Length,
//     BOOLEAN ReturnSingleEntry, BOOLEAN RestartScan, PULONG Context,
//     PULONG ReturnLength)
void ntdll_NtQueryDirectoryObject(Marshaler& m, NtdllExtManager& mgr) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 length = static_cast<u32>(m.arg(2));
    const bool single = (m.arg(3) & 0xFFu) != 0;
    const bool restart = (m.arg(4) & 0xFFu) != 0;
    const GuestAddr context_ptr = m.arg_ptr(5);
    const GuestAddr return_length = m.arg_ptr(6);
    const bool is64 = m.cpu_is_64bit();
    std::shared_ptr<NamespaceNode> node;
    if (const u32 st = node_for(mgr, h, HandleType::Directory, kDirectoryQuery, node);
        st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    if (context_ptr == 0) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    u32 index = 0;
    if (!restart) {
        const auto context = m.read_u32(context_ptr);
        if (context.is_err()) {
            m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
            return;
        }
        index = context.value();
    }
    const std::vector<NamespaceEntry> entries = namespace_entries(*node);
    const u32 us = is64 ? 16u : 8u;
    const u32 odi = 2u * us;
    const auto set_length = [&](u32 value) {
        if (return_length != 0) (void)m.write_u32(return_length, value);
    };
    if (index >= entries.size()) {
        set_length(is64 ? odi : 0u);
        m.set_return(kStatusNoMoreEntries);
        return;
    }
    const auto strings = [](const NamespaceEntry& e) {
        return static_cast<u32>(e.name.size() * 2 + 2 + e.type.size() * 2 + 2);
    };
    // How many entries fit.
    u32 count = 0;
    u32 string_bytes = 0;
    const u32 available = static_cast<u32>(entries.size()) - index;
    const u32 wanted = single ? 1u : available;
    while (count < wanted) {
        const u32 next = string_bytes + strings(entries[index + count]);
        if ((count + 2u) * odi + next > length) break;
        string_bytes = next;
        ++count;
    }
    if (count == 0) {
        set_length(2u * odi + strings(entries[index]));
        m.set_return(nt_status::STATUS_BUFFER_TOO_SMALL);
        return;
    }
    const u32 total = (count + 1u) * odi + string_bytes;
    std::vector<u8> out(total, 0);
    u32 cursor = (count + 1u) * odi;
    const auto put_string = [&](u32 slot, const std::u16string& s) {
        const u16 bytes = static_cast<u16>(s.size() * 2);
        const u16 maximum = static_cast<u16>(bytes + 2);
        std::memcpy(out.data() + slot, &bytes, 2);
        std::memcpy(out.data() + slot + 2, &maximum, 2);
        const u64 address = buffer + cursor;
        std::memcpy(out.data() + slot + (is64 ? 8u : 4u), &address, is64 ? 8u : 4u);
        for (usize i = 0; i < s.size(); ++i) {
            const u16 c = static_cast<u16>(s[i]);
            std::memcpy(out.data() + cursor + i * 2, &c, 2);
        }
        cursor += maximum;
    };
    for (u32 i = 0; i < count; ++i) {
        put_string(i * odi, entries[index + i].name);
        put_string(i * odi + us, entries[index + i].type);
    }
    if (m.memory().write_bytes(buffer, reinterpret_cast<const Byte*>(out.data()), out.size()).is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    (void)m.write_u32(context_ptr, index + count);
    set_length(total);
    m.set_return(count < wanted ? kStatusMoreEntries : nt_status::STATUS_SUCCESS);
}

// NTSTATUS NtQuerySymbolicLinkObject(HANDLE, PUNICODE_STRING LinkTarget,
//                                    PULONG ReturnedLength)
void ntdll_NtQuerySymbolicLinkObject(Marshaler& m, NtdllExtManager& mgr) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr target = m.arg_ptr(1);
    const GuestAddr returned = m.arg_ptr(2);
    std::shared_ptr<NamespaceNode> node;
    if (const u32 st = node_for(mgr, h, HandleType::SymbolicLink, kSymbolicLinkQuery, node);
        st != nt_status::STATUS_SUCCESS) {
        m.set_return(st);
        return;
    }
    const auto maximum = m.read_u16(target + 2);
    const GuestAddr buffer = m.cpu_is_64bit() ? m.read_u64(target + 8).value_or(0)
                                              : m.read_u32(target + 4).value_or(0);
    if (target == 0 || maximum.is_err()) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
        return;
    }
    const std::u16string text = namespace_link_target(*node);
    const u32 bytes = static_cast<u32>(text.size() * 2);
    if (returned != 0) (void)m.write_u32(returned, bytes + 2);
    if (maximum.value() < bytes) {
        m.set_return(nt_status::STATUS_BUFFER_TOO_SMALL);
        return;
    }
    for (usize i = 0; i < text.size(); ++i) {
        if (m.write_u16(buffer + i * 2, static_cast<u16>(text[i])).is_err()) {
            m.set_return(nt_status::STATUS_ACCESS_VIOLATION);
            return;
        }
    }
    if (maximum.value() >= bytes + 2) (void)m.write_u16(buffer + bytes, 0);
    (void)m.write_u16(target, static_cast<u16>(bytes));
    m.set_return(nt_status::STATUS_SUCCESS);
}

using Service = void (*)(Marshaler&, NtdllExtManager&);

void push(DllExports& exports, NtdllExtManager& mgr, const char* name, u16 ordinal,
          Service service, u16 stdcall_bytes) {
    exports.entries.push_back(ExportEntry{
        name, ordinal, [&mgr, service](Marshaler& m) { service(m, mgr); }, stdcall_bytes});
}

}  // namespace

void add_namespace_open_service(NtdllExtManager& mgr, DllExports& exports, u16& ordinal,
                                const char* name, u16 stdcall_bytes) {
    const std::string_view n = name;
    const Service service = n == "NtOpenDirectoryObject"      ? ntdll_NtOpenDirectoryObject
                          : n == "NtQueryDirectoryObject"     ? ntdll_NtQueryDirectoryObject
                          : n == "NtOpenSymbolicLinkObject"   ? ntdll_NtOpenSymbolicLinkObject
                                                              : ntdll_NtQuerySymbolicLinkObject;
    push(exports, mgr, name, ordinal++, service, stdcall_bytes);
}

void append_namespace_service_exports(NtdllExtManager& mgr, DllExports& exports) {
    push(exports, mgr, "NtCreateDirectoryObject", 0, ntdll_NtCreateDirectoryObject, 12);
    push(exports, mgr, "NtCreateDirectoryObjectEx", 0, ntdll_NtCreateDirectoryObjectEx, 20);
    push(exports, mgr, "NtCreateSymbolicLinkObject", 0, ntdll_NtCreateSymbolicLinkObject, 16);
}

}  // namespace vitreo::winapi::ntdll
