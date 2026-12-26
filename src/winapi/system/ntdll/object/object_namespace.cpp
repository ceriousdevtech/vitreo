// SPDX-License-Identifier: LGPL-2.1-only

/// @file object_namespace.cpp
/// @brief The NT object namespace tree (see object_namespace.hpp).

#include "winapi/system/ntdll/object/object_namespace.hpp"

#include "winapi/system/ntdll/nt_event.hpp"
#include "winapi/system/ntdll/nt_status.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/object/named_object_directory.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"

#include <algorithm>
#include <map>
#include <mutex>

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kStatusObjectNameExists = 0x40000000u;
constexpr u32 kStatusObjectNameInvalid = 0xC0000033u;
constexpr u32 kStatusObjectNameNotFound = 0xC0000034u;
constexpr u32 kStatusObjectNameCollision = 0xC0000035u;
constexpr u32 kStatusObjectPathNotFound = 0xC000003Au;
constexpr u32 kStatusObjectPathSyntaxBad = 0xC000003Bu;
constexpr u32 kStatusReparseLimit = 0xC000046Fu;  // STATUS_REPARSE_POINT_NOT_RESOLVED

constexpr u32 kStandardRead = 0x00020000u;
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kGenericExecute = 0x20000000u;
constexpr u32 kGenericAll = 0x10000000u;
constexpr u32 kMaximumAllowed = 0x02000000u;

/// What a user handle may hold (nt_namespace_probe "open ... max"): the
/// system directories allow query and traverse, \BaseNamedObjects also
/// creating, the session directory and user directories everything.
constexpr u32 kSystemDirectoryAccess = kStandardRead | kDirectoryQuery | kDirectoryTraverse;
constexpr u32 kGlobalDirectoryAccess = kStandardRead | 0xFu;
constexpr u32 kSystemLinkAccess = kStandardRead | kSymbolicLinkQuery;

std::u16string fold(std::u16string_view s) {
    std::u16string out(s);
    for (auto& c : out) {
        if (c >= u'a' && c <= u'z') c = static_cast<char16_t>(c - u'a' + u'A');
    }
    return out;
}

std::u16string widen(std::string_view s) { return std::u16string(s.begin(), s.end()); }

std::string narrow(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char16_t c : s) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
        } else if (c < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

}  // namespace

struct NamespaceNode {
    bool directory{true};
    bool permanent{false};
    u32 maximum{kDirectoryAllAccess};
    std::u16string name;  ///< last component as created ("" for \ or unnamed)
    std::u16string target;  ///< symbolic link target
    NamespaceNode* parent{nullptr};
    std::map<std::u16string, std::shared_ptr<NamespaceNode>> children;  ///< folded name
    std::vector<std::u16string> order;  ///< folded names, creation order
    u32 handles{0};
    bool linked{false};  ///< reachable from the root
};

namespace {

struct HandleHolder {
    std::shared_ptr<NamespaceNode> node;
};

std::recursive_mutex g_mutex;
std::shared_ptr<NamespaceNode> g_root;
DosDeviceProvider g_dos_devices;

std::u16string path_of(const NamespaceNode& node) {
    if (node.parent == nullptr) return node.linked ? u"\\" : u"";
    std::u16string parent = path_of(*node.parent);
    if (parent.empty() && !node.parent->linked) return u"";
    return (parent == u"\\" ? parent : parent + u"\\") + node.name;
}

std::shared_ptr<NamespaceNode> add(NamespaceNode& parent, std::u16string_view name, bool directory,
                                   u32 maximum, std::u16string_view target = {}) {
    auto node = std::make_shared<NamespaceNode>();
    node->directory = directory;
    node->permanent = true;
    node->maximum = maximum;
    node->name = std::u16string(name);
    node->target = std::u16string(target);
    node->parent = &parent;
    node->linked = true;
    const std::u16string key = fold(name);
    parent.children[key] = node;
    parent.order.push_back(key);
    return node;
}

std::u16string session_text() { return widen(std::to_string(kVitreoSessionId)); }

/// The fixed tree (nt_namespace_probe root / bno / sbno / sessions /
/// global?? listings and link targets). Built on first use.
NamespaceNode& root_locked() {
    if (g_root != nullptr) return *g_root;
    g_root = std::make_shared<NamespaceNode>();
    g_root->permanent = true;
    g_root->linked = true;
    g_root->maximum = kSystemDirectoryAccess;
    NamespaceNode& root = *g_root;
    const std::u16string session = session_text();
    const std::u16string sbno = u"\\Sessions\\" + session + u"\\BaseNamedObjects";
    add(root, u"ObjectTypes", true, kSystemDirectoryAccess);
    auto sessions = add(root, u"Sessions", true, kSystemDirectoryAccess);
    add(root, u"Windows", true, kSystemDirectoryAccess);
    auto dos = add(root, u"GLOBAL??", true, kSystemDirectoryAccess);
    add(root, u"RPC Control", true, kSystemDirectoryAccess);
    add(root, u"DosDevices", false, kSystemLinkAccess, u"\\??");
    add(root, u"KnownDlls32", true, kSystemDirectoryAccess);
    auto bno = add(root, u"BaseNamedObjects", true, kGlobalDirectoryAccess);
    add(root, u"KnownDlls", true, kSystemDirectoryAccess);
    add(root, u"Device", true, kSystemDirectoryAccess);

    add(*bno, u"Local", false, kSystemLinkAccess, u"\\BaseNamedObjects");
    add(*bno, u"Session", false, kSystemLinkAccess, u"\\Sessions\\BNOLINKS");
    add(*bno, u"Global", false, kSystemLinkAccess, u"\\BaseNamedObjects");
    add(*bno, u"Restricted", true, kSystemDirectoryAccess);

    add(*sessions, u"0", true, kSystemDirectoryAccess);
    auto mine = add(*sessions, session, true, kSystemDirectoryAccess);
    auto links = add(*sessions, u"BNOLINKS", true, kSystemDirectoryAccess);
    add(*links, session, false, kSystemLinkAccess, sbno);
    auto session_bno = add(*mine, u"BaseNamedObjects", true, kDirectoryAllAccess);
    add(*session_bno, u"Local", false, kSystemLinkAccess, sbno);
    add(*session_bno, u"Session", false, kSystemLinkAccess, u"\\Sessions\\BNOLINKS");
    add(*session_bno, u"Global", false, kSystemLinkAccess, u"\\BaseNamedObjects");

    add(*dos, u"CONIN$", false, kSystemLinkAccess, u"\\Device\\ConDrv\\CurrentIn");
    add(*dos, u"CONOUT$", false, kSystemLinkAccess, u"\\Device\\ConDrv\\CurrentOut");
    add(*dos, u"Global", false, kSystemLinkAccess, u"\\GLOBAL??");
    add(*dos, u"MAILSLOT", false, kSystemLinkAccess, u"\\Device\\Mailslot");
    add(*dos, u"PIPE", false, kSystemLinkAccess, u"\\Device\\NamedPipe");
    add(*dos, u"GLOBALROOT", false, kSystemLinkAccess, u"");
    add(*dos, u"NUL", false, kSystemLinkAccess, u"\\Device\\Null");
    if (g_dos_devices) {
        for (const auto& [drive, device] : g_dos_devices()) {
            add(*dos, widen(drive), false, kSystemLinkAccess, widen(device));
            // \SystemRoot names the Windows directory on the system volume.
            if (drive == "C:") add(root, u"SystemRoot", false, kSystemLinkAccess, widen(device) + u"\\Windows");
        }
    }
    return root;
}

/// Split a path into components; false for an empty component.
bool split(std::u16string_view path, std::vector<std::u16string>& out) {
    out.clear();
    usize start = 0;
    while (start <= path.size()) {
        const usize end = std::min(path.find(u'\\', start), path.size());
        if (end == start) return false;
        out.emplace_back(path.substr(start, end - start));
        start = end + 1;
        if (end == path.size()) break;
    }
    return true;
}

/// True when the registry key @p key names a kernel object.
bool object_exists(const NamespaceNode& parent, std::u16string_view leaf) {
    return named_object_exists(namespace_object_key(parent, leaf));
}

std::shared_ptr<NamespaceNode> self_of(NamespaceNode& node) {
    if (node.parent == nullptr) return node.linked ? g_root : nullptr;
    auto found = node.parent->children.find(fold(node.name));
    return found == node.parent->children.end() ? nullptr : found->second;
}

u32 lookup_locked(NamespaceNode* start, std::u16string path, bool follow_last,
                  NamespaceLookup& out) {
    NamespaceNode& root = root_locked();
    for (int reparse = 0; reparse < 32; ++reparse) {
        NamespaceNode* dir = start;
        if (dir == nullptr) {
            // Absolute: "\??" is the caller's DOS-device directory, which
            // falls back to \GLOBAL??.
            if (path.empty() || path.front() != u'\\') return kStatusObjectPathSyntaxBad;
            path.erase(0, 1);
            dir = &root;
            if (path == u"??" || path.starts_with(u"??\\")) {
                path = u"GLOBAL??" + path.substr(2);
            }
            if (path.empty()) {
                out.parent.reset();
                out.leaf.clear();
                out.node = g_root;
                return nt_status::STATUS_SUCCESS;
            }
        }
        std::vector<std::u16string> parts;
        if (!split(path, parts)) return kStatusObjectNameInvalid;
        bool reparsed = false;
        for (usize i = 0; i < parts.size(); ++i) {
            const bool last = i + 1 == parts.size();
            auto found = dir->children.find(fold(parts[i]));
            std::shared_ptr<NamespaceNode> child =
                found == dir->children.end() ? nullptr : found->second;
            if (child != nullptr && !child->directory && (!last || follow_last)) {
                std::u16string rest;
                for (usize j = i + 1; j < parts.size(); ++j) rest += u"\\" + parts[j];
                path = (child->target.empty() ? u"" : child->target) + rest;
                if (path.empty()) path = u"\\";
                start = nullptr;
                reparsed = true;
                break;
            }
            if (last) {
                out.parent = self_of(*dir);
                out.leaf = parts[i];
                out.node = child;
                return nt_status::STATUS_SUCCESS;
            }
            if (child == nullptr) {
                return object_exists(*dir, parts[i]) ? nt_status::STATUS_OBJECT_TYPE_MISMATCH
                                                     : kStatusObjectPathNotFound;
            }
            dir = child.get();
        }
        if (!reparsed) break;
    }
    return kStatusReparseLimit;
}

}  // namespace

void set_namespace_dos_device_provider(DosDeviceProvider provider) {
    std::lock_guard lock(g_mutex);
    g_dos_devices = std::move(provider);
}

u32 namespace_lookup(const HandleTable* handles, u64 root, std::u16string_view path,
                     bool follow_last, NamespaceLookup& out) {
    std::lock_guard lock(g_mutex);
    (void)root_locked();
    NamespaceNode* start = nullptr;
    std::shared_ptr<NamespaceNode> keep;
    if (root != 0) {
        if (handles == nullptr) return nt_status::STATUS_INVALID_HANDLE;
        const Handle h = static_cast<Handle>(root);
        const HandleType type = handles->get_type(h);
        if (type == HandleType::Invalid || h != root) return nt_status::STATUS_INVALID_HANDLE;
        if (type != HandleType::Directory) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
        keep = namespace_node_for_handle(*handles, h);
        if (keep == nullptr) return nt_status::STATUS_INVALID_HANDLE;
        if (!path.empty() && path.front() == u'\\') return kStatusObjectPathSyntaxBad;
        if (path.empty()) return kStatusObjectNameInvalid;
        start = keep.get();
        if (!start->linked) {
            // An unnamed (or deleted) directory: its own entries only.
            std::vector<std::u16string> parts;
            if (!split(path, parts)) return kStatusObjectNameInvalid;
            NamespaceNode* dir = start;
            for (usize i = 0; i + 1 < parts.size(); ++i) {
                auto found = dir->children.find(fold(parts[i]));
                if (found == dir->children.end() || !found->second->directory) {
                    return kStatusObjectPathNotFound;
                }
                dir = found->second.get();
            }
            out.parent = dir == start ? keep : self_of(*dir);
            out.leaf = parts.back();
            auto found = dir->children.find(fold(parts.back()));
            out.node = found == dir->children.end() ? nullptr : found->second;
            return nt_status::STATUS_SUCCESS;
        }
    }
    return lookup_locked(start, std::u16string(path), follow_last, out);
}

u32 namespace_absolute_path(const HandleTable* handles, u64 root, std::u16string_view name,
                            std::string& absolute) {
    if (root == 0) {
        absolute = narrow(name);
        return nt_status::STATUS_SUCCESS;
    }
    std::lock_guard lock(g_mutex);
    if (handles == nullptr) return nt_status::STATUS_INVALID_HANDLE;
    const Handle h = static_cast<Handle>(root);
    const HandleType type = handles->get_type(h);
    if (type == HandleType::Invalid || h != root) return nt_status::STATUS_INVALID_HANDLE;
    if (type != HandleType::Directory) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    if (name.empty()) return kStatusObjectNameInvalid;
    if (name.front() == u'\\') return kStatusObjectPathSyntaxBad;
    auto node = namespace_node_for_handle(*handles, h);
    if (node == nullptr) return nt_status::STATUS_INVALID_HANDLE;
    const std::u16string base = path_of(*node);
    if (base.empty()) return kStatusObjectPathNotFound;  // unnamed / deleted directory
    absolute = narrow((base == u"\\" ? base : base + u"\\") + std::u16string(name));
    return nt_status::STATUS_SUCCESS;
}

std::string namespace_object_key(const NamespaceNode& parent, std::u16string_view leaf) {
    std::lock_guard lock(g_mutex);
    const std::u16string dir = path_of(parent);
    const std::u16string session = u"\\Sessions\\" + session_text() + u"\\BaseNamedObjects";
    const std::u16string global = u"\\BaseNamedObjects";
    const auto under = [&](const std::u16string& base, std::u16string& rel) {
        if (fold(dir) == fold(base)) {
            rel.clear();
            return true;
        }
        if (dir.size() > base.size() && fold(dir.substr(0, base.size())) == fold(base) &&
            dir[base.size()] == u'\\') {
            rel = dir.substr(base.size() + 1) + u"\\";
            return true;
        }
        return false;
    };
    std::u16string rel;
    if (under(session, rel)) return narrow(rel + std::u16string(leaf));
    if (under(global, rel)) return "Global\\" + narrow(rel + std::u16string(leaf));
    return narrow((dir == u"\\" ? dir : dir + u"\\") + std::u16string(leaf));
}

u32 namespace_create(const HandleTable* handles, u64 root, std::u16string_view path,
                     bool symbolic_link, std::u16string_view link_target, bool open_if,
                     std::shared_ptr<NamespaceNode>& out) {
    std::lock_guard lock(g_mutex);
    (void)root_locked();
    if (path.empty() && !symbolic_link) {
        out = std::make_shared<NamespaceNode>();  // unnamed directory
        return nt_status::STATUS_SUCCESS;
    }
    NamespaceLookup where;
    if (const u32 st = namespace_lookup(handles, root, path, /*follow_last=*/false, where);
        st != nt_status::STATUS_SUCCESS) {
        return st;
    }
    if (where.parent == nullptr) return kStatusObjectNameCollision;  // "\"
    if (where.node != nullptr) {
        if (where.node->directory == !symbolic_link && open_if) {
            out = where.node;
            return kStatusObjectNameExists;
        }
        return where.node->directory == !symbolic_link ? kStatusObjectNameCollision
                                                       : nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (object_exists(*where.parent, where.leaf)) return nt_status::STATUS_OBJECT_TYPE_MISMATCH;
    const u32 needed = symbolic_link ? kDirectoryCreateObject : kDirectoryCreateSubdirectory;
    if ((where.parent->maximum & needed) == 0) return nt_status::STATUS_ACCESS_DENIED;
    auto node = std::make_shared<NamespaceNode>();
    node->directory = !symbolic_link;
    node->maximum = symbolic_link ? kSymbolicLinkAllAccess : kDirectoryAllAccess;
    node->name = where.leaf;
    node->target = std::u16string(link_target);
    node->parent = where.parent.get();
    node->linked = where.parent->linked;
    const std::u16string key = fold(where.leaf);
    where.parent->children[key] = node;
    where.parent->order.push_back(key);
    out = node;
    return nt_status::STATUS_SUCCESS;
}

bool namespace_is_directory(const NamespaceNode& node) { return node.directory; }
u32 namespace_maximum_access(const NamespaceNode& node) { return node.maximum; }

std::u16string namespace_path(const NamespaceNode& node) {
    std::lock_guard lock(g_mutex);
    return path_of(node);
}

std::u16string namespace_link_target(const NamespaceNode& node) { return node.target; }

std::vector<NamespaceEntry> namespace_entries(const NamespaceNode& node) {
    std::lock_guard lock(g_mutex);
    std::vector<NamespaceEntry> entries;
    for (const auto& key : node.order) {
        auto found = node.children.find(key);
        if (found == node.children.end()) continue;
        entries.push_back({found->second->name,
                           found->second->directory ? u"Directory" : u"SymbolicLink"});
    }
    const std::u16string dir = fold(path_of(node));
    if (dir.empty()) return entries;
    for (const auto& [key, kind] : named_objects_snapshot()) {
        const std::string nt = key.starts_with("\\") ? key : win32_object_name_to_nt(key);
        const std::u16string wide = widen(nt);
        const usize slash = wide.rfind(u'\\');
        if (slash == std::u16string::npos) continue;
        const std::u16string parent = slash == 0 ? u"\\" : wide.substr(0, slash);
        if (fold(parent) != dir) continue;
        const char16_t* type = nullptr;
        switch (kind) {
        case NamedObjectKind::FileMapping: type = u"Section"; break;
        case NamedObjectKind::Event: type = u"Event"; break;
        case NamedObjectKind::Mutex: type = u"Mutant"; break;
        case NamedObjectKind::Semaphore: type = u"Semaphore"; break;
        case NamedObjectKind::WaitableTimer: type = u"Timer"; break;
        case NamedObjectKind::Job: type = u"Job"; break;
        case NamedObjectKind::SharedResource: type = nullptr; break;
        }
        if (type != nullptr) entries.push_back({wide.substr(slash + 1), type});
    }
    return entries;
}

u32 namespace_granted_access(bool directory, u32 desired, u32 maximum, u32& granted) {
    const u32 all = directory ? kDirectoryAllAccess : kSymbolicLinkAllAccess;
    const u32 specific = directory ? 0xFu : 0x1u;
    granted = desired & (all | 0x00100000u /*SYNCHRONIZE*/);
    // Generic mapping (nt_namespace_probe "open bno generic_read"
    // granted=20003): read and execute = query | traverse, write = create.
    if ((desired & kGenericRead) != 0) granted |= kStandardRead | (directory ? 0x3u : 0x1u);
    if ((desired & kGenericExecute) != 0) granted |= kStandardRead | (directory ? 0x3u : 0x1u);
    if ((desired & kGenericWrite) != 0) granted |= kStandardRead | (directory ? 0xCu : 0u);
    if ((desired & kGenericAll) != 0) granted |= all;
    (void)specific;
    if ((desired & kMaximumAllowed) != 0) {
        granted |= maximum;
    } else if (granted == 0) {
        return nt_status::STATUS_ACCESS_DENIED;  // "open access0"
    }
    if ((granted & ~maximum & ~0x00100000u) != 0) return nt_status::STATUS_ACCESS_DENIED;
    return nt_status::STATUS_SUCCESS;
}

Handle namespace_allocate_handle(HandleTable& handles, std::shared_ptr<NamespaceNode> node,
                                 u32 access, bool inherit) {
    if (node == nullptr) return NULL_HANDLE;
    const HandleType type = node->directory ? HandleType::Directory : HandleType::SymbolicLink;
    {
        std::lock_guard lock(g_mutex);
        ++node->handles;
    }
    auto* holder = new HandleHolder{std::move(node)};
    const Handle handle =
        handles.allocate(type, holder, inherit ? HandleFlags::Inherit : 0u, access);
    if (handle == NULL_HANDLE) namespace_release_handle_object(holder);
    return handle;
}

std::shared_ptr<NamespaceNode> namespace_node_for_handle(const HandleTable& handles, Handle handle) {
    const HandleType type = handles.get_type(handle);
    if (type != HandleType::Directory && type != HandleType::SymbolicLink) return nullptr;
    auto* holder = static_cast<HandleHolder*>(handles.get(handle, type));
    return holder == nullptr ? nullptr : holder->node;
}

void namespace_release_handle_object(void* object) noexcept {
    auto* holder = static_cast<HandleHolder*>(object);
    if (holder == nullptr) return;
    {
        std::lock_guard lock(g_mutex);
        NamespaceNode& node = *holder->node;
        if (node.handles > 0) --node.handles;
        // A temporary directory or link leaves the namespace with its last
        // handle ("reopen after close", "event after dir close").
        if (node.handles == 0 && !node.permanent && node.parent != nullptr) {
            const std::u16string key = fold(node.name);
            NamespaceNode* parent = node.parent;
            auto found = parent->children.find(key);
            if (found != parent->children.end() && found->second.get() == &node) {
                parent->children.erase(found);
                parent->order.erase(std::remove(parent->order.begin(), parent->order.end(), key),
                                    parent->order.end());
            }
            node.linked = false;
            node.parent = nullptr;
        }
    }
    delete holder;
}

}  // namespace vitreo::winapi::ntdll
