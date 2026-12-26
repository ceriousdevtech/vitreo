// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file object_namespace.hpp
/// @brief The NT object namespace: object directories and symbolic links,
///        and how a named kernel object's NT path maps to the name its
///        registry (SyncManager, FileMappingManager) keys it by.
///
/// Contract: Learn (Object Directories, Object Names, NtCreateDirectoryObject,
/// NtOpenDirectoryObject, NtQueryDirectoryObject, NtCreateSymbolicLinkObject,
/// NtOpenSymbolicLinkObject, NtQuerySymbolicLinkObject, Kernel object
/// namespaces) and tools/oracle_probe/nt_namespace_probe.c (x64 / x86):
///  - the tree: \ (BaseNamedObjects, GLOBAL??, KnownDlls, KnownDlls32,
///    Sessions, Device, ObjectTypes, RPC Control, Windows, the DosDevices
///    link to \??); \BaseNamedObjects with the links Global and Local (both
///    to \BaseNamedObjects) and Session (\Sessions\BNOLINKS);
///    \Sessions\N\BaseNamedObjects with Global (\BaseNamedObjects), Local
///    (itself) and Session; \Sessions\BNOLINKS\N linking to it; \GLOBAL??
///    with one link per drive, NUL, PIPE, MAILSLOT, CONIN$, CONOUT$, Global
///    (\GLOBAL??) and GLOBALROOT (empty target = the root); "\??" is the
///    caller's DOS-device directory, which looks up \GLOBAL??.
///  - names are case-insensitive; an empty component is
///    STATUS_OBJECT_NAME_INVALID; a relative name without RootDirectory (or
///    an absolute one with it) STATUS_OBJECT_PATH_SYNTAX_BAD; a missing
///    intermediate directory STATUS_OBJECT_PATH_NOT_FOUND; a component that
///    is another object STATUS_OBJECT_TYPE_MISMATCH. Links are followed in
///    every component, the last one too unless OBJ_OPENLINK.
///  - a user may create in \BaseNamedObjects, the session directory and the
///    directories created below them, not in \ or \GLOBAL?? (access denied);
///    a directory or link without OBJ_PERMANENT lives while a handle names
///    it; OBJ_PERMANENT needs SeCreatePermanentPrivilege.
/// Win32 object names are names relative to the session directory ("Global\"
/// and "Local\" are its links), so an object at
/// \Sessions\N\BaseNamedObjects\dir\x is the Win32 name "dir\x" and one at
/// \BaseNamedObjects\dir\x is "Global\dir\x" -- the keys the registries use.
/// The namespace is per process: directories a process creates are visible
/// to its own handles and names.

#include <vitreo/common.hpp>
#include "winapi/core/handle_type.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::winapi {
class HandleTable;
}

namespace vitreo::winapi::inline ntdll {

struct NamespaceNode;

/// Directory access rights (winnt.h / Learn ZwCreateDirectoryObject).
inline constexpr u32 kDirectoryQuery = 0x0001u;
inline constexpr u32 kDirectoryTraverse = 0x0002u;
inline constexpr u32 kDirectoryCreateObject = 0x0004u;
inline constexpr u32 kDirectoryCreateSubdirectory = 0x0008u;
inline constexpr u32 kDirectoryAllAccess = 0x000F000Fu;
inline constexpr u32 kSymbolicLinkQuery = 0x0001u;
inline constexpr u32 kSymbolicLinkAllAccess = 0x000F0001u;

/// One directory entry as NtQueryDirectoryObject reports it.
struct NamespaceEntry {
    std::u16string name;
    std::u16string type;
};

/// What a path names: its parent directory and last component, and the
/// directory or link that component is, if any.
struct NamespaceLookup {
    std::shared_ptr<NamespaceNode> parent;
    std::u16string leaf;
    std::shared_ptr<NamespaceNode> node;
};

/// The drives \GLOBAL?? links to their devices: {"C:", "\Device\..."}.
using DosDeviceProvider = std::function<std::vector<std::pair<std::string, std::string>>()>;
void set_namespace_dos_device_provider(DosDeviceProvider provider);

/// Resolve @p path (absolute, or relative to the directory handle @p root)
/// to its parent directory and leaf. @p follow_last follows a link in the
/// last component. Returns an NTSTATUS.
[[nodiscard]] u32 namespace_lookup(const HandleTable* handles, u64 root, std::u16string_view path,
                                   bool follow_last, NamespaceLookup& out);

/// The absolute NT path @p name names relative to directory handle @p root
/// (STATUS_OBJECT_TYPE_MISMATCH for a handle that is not a directory,
/// STATUS_INVALID_HANDLE for none, STATUS_OBJECT_PATH_SYNTAX_BAD for an
/// absolute @p name, STATUS_OBJECT_NAME_INVALID for an empty one).
[[nodiscard]] u32 namespace_absolute_path(const HandleTable* handles, u64 root,
                                          std::u16string_view name, std::string& absolute);

/// The registry key (Win32 object name) of the object @p leaf in @p parent.
[[nodiscard]] std::string namespace_object_key(const NamespaceNode& parent, std::u16string_view leaf);

/// Create a directory (@p link_target empty) or a symbolic link at @p path
/// relative to @p root. Returns an NTSTATUS (STATUS_OBJECT_NAME_EXISTS with
/// @p open_if and an existing node of the same kind). An empty @p path
/// creates an unnamed directory.
[[nodiscard]] u32 namespace_create(const HandleTable* handles, u64 root, std::u16string_view path,
                                   bool symbolic_link, std::u16string_view link_target,
                                   bool open_if, std::shared_ptr<NamespaceNode>& out);

/// True for a directory node, false for a symbolic link.
[[nodiscard]] bool namespace_is_directory(const NamespaceNode& node);
/// The most a user handle to @p node may hold.
[[nodiscard]] u32 namespace_maximum_access(const NamespaceNode& node);
/// The node's absolute path ("" for an unnamed directory).
[[nodiscard]] std::u16string namespace_path(const NamespaceNode& node);
/// A link's target.
[[nodiscard]] std::u16string namespace_link_target(const NamespaceNode& node);
/// A directory's entries: its directories and links, then the named objects
/// whose key places them in it.
[[nodiscard]] std::vector<NamespaceEntry> namespace_entries(const NamespaceNode& node);

/// Map GENERIC_* / MAXIMUM_ALLOWED for a directory (@p directory) or link
/// and check it against @p maximum. Returns an NTSTATUS.
[[nodiscard]] u32 namespace_granted_access(bool directory, u32 desired, u32 maximum, u32& granted);

/// A handle to @p node (HandleType::Directory / SymbolicLink); the node lives
/// while a handle names it.
[[nodiscard]] Handle namespace_allocate_handle(HandleTable& handles,
                                               std::shared_ptr<NamespaceNode> node,
                                               u32 access, bool inherit);
[[nodiscard]] std::shared_ptr<NamespaceNode> namespace_node_for_handle(const HandleTable& handles,
                                                                       Handle handle);
/// HandleTable close hook for Directory / SymbolicLink handles.
void namespace_release_handle_object(void* object) noexcept;

}  // namespace vitreo::winapi::ntdll
