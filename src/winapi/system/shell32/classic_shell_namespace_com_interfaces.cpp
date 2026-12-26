// SPDX-License-Identifier: LGPL-2.1-only

/// @file classic_shell_namespace_com_interfaces.cpp
/// @brief shell32.dll classic shell namespace objects.
///
/// SHGetDesktopFolder and SHGetMalloc with their IShellFolder, IEnumIDList and
/// IMalloc objects, and the PIDL helpers they use.

#include "shell_paths.hpp"
#include "winapi/system/shell32/shell_paths_internal.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <cstdio>
#include <spawn.h>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

namespace vitreo::winapi::inline shell32 {

// =============================================================================
// Classic shell namespace COM interfaces
// =============================================================================

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kSFalse = 1;
constexpr u32 kENoInterface = 0x80004002u;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kENotImpl = 0x80004001u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
constexpr u32 kSfgaoFolder = 0x20000000u;
constexpr u32 kSfgaoFileSystem = 0x40000000u;
constexpr u32 kSfgaoHasSubfolder = 0x80000000u;

/// IUnknown, IMalloc, IShellFolder and IEnumIDList all have the COM-base
/// IID form {XXXXXXXX-0000-0000-C000-000000000046}; compare all 16 bytes.
bool shell_iid_matches(Marshaler& m, GuestAddr iid, u32 data1) {
    if (iid == 0) return false;
    static constexpr u8 kTail[12] = {0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    auto value = m.read_u32(iid);
    if (value.is_err() || value.value() != data1) return false;
    for (u32 i = 0; i < 12; ++i) {
        auto byte = m.read_u8(iid + 4 + i);
        if (byte.is_err() || byte.value() != kTail[i]) return false;
    }
    return true;
}

/// Pointer-width vtable for a Vitreo-built shell COM object: the interface
/// pointer's first slot points at `count` thunk addresses of guest width.
bool write_shell_vtable(GuestMemory& memory, ThunkRegistry& thunks,
                        GuestAddr object, bool is64,
                        const char* const* names, usize count) {
    const u32 ptr = is64 ? 8u : 4u;
    const GuestAddr vtable = object + ptr;
    auto put = [&](GuestAddr at, u64 value) {
        return is64 ? memory.write_u64(at, value).is_ok()
                    : memory.write_u32(at, static_cast<u32>(value)).is_ok();
    };
    if (!put(object, vtable)) return false;
    for (usize index = 0; index < count; ++index) {
        auto thunk = thunks.get_thunk_address("shell32.dll", names[index]);
        if (thunk.is_err() || !put(vtable + index * ptr, thunk.value())) {
            VITREO_TRACE("[shell32] shell vtable: missing thunk %s\n", names[index]);
            return false;
        }
    }
    return true;
}

std::string shell_leaf_name(const std::string& path) {
    if (path == "shell:Drives") return "My Computer";
    if (path.size() == 3 && path[1] == ':') return path.substr(0, 2);
    const usize slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

GuestAddr ShellPathManager::create_pidl(const std::string& path) {
    std::lock_guard lock(m_shell_allocation_mutex);
    // ITEMIDLISTs "are always allocated with the Component Object Model (COM)
    // task allocator" (Learn, SHGetMalloc), so ILFree, SHFree, IMalloc::Free
    // and CoTaskMemFree must all accept them.
    const u32 item_size = static_cast<u32>(2 + path.size() + 1);
    GuestAddr pidl = m_task_memory.allocate(item_size + 2);
    if (pidl == 0) return 0;

    (void)m_memory.write_u16(pidl, static_cast<u16>(item_size));
    if (!path.empty()) {
        (void)m_memory.write_bytes(pidl + 2,
                                   reinterpret_cast<const Byte*>(path.data()), path.size());
    }
    (void)m_memory.write_u8(pidl + 2 + path.size(), 0);
    (void)m_memory.write_u16(pidl + item_size, 0);
    m_pidl_paths[pidl] = std::wstring(path.begin(), path.end());
    return pidl;
}

bool ShellPathManager::pidl_path(GuestAddr pidl, std::string& path) const {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_pidl_paths.find(pidl);
    if (it != m_pidl_paths.end()) {
        path.assign(it->second.begin(), it->second.end());
        return true;
    }

    auto size_result = m_memory.read_u16(pidl);
    if (size_result.is_err()) return false;
    const u16 item_size = size_result.value();
    if (item_size < 3 || !m_memory.is_mapped(pidl, static_cast<usize>(item_size) + 2)) {
        return false;
    }

    std::vector<Byte> payload(item_size - 2);
    if (m_memory.read_bytes(pidl + 2, payload.data(), payload.size()).is_err() ||
        payload.back() != 0) {
        return false;
    }
    auto terminator = std::find(payload.begin(), payload.end(), static_cast<Byte>(0));
    path.assign(reinterpret_cast<const char*>(payload.data()),
                static_cast<usize>(terminator - payload.begin()));
    return !path.empty();
}

GuestAddr ShellPathManager::create_shell_folder(const std::string& path, bool is64) {
    std::lock_guard lock(m_shell_allocation_mutex);
    if (m_thunk_registry == nullptr) {
        VITREO_TRACE("[shell32] create_shell_folder: no thunk registry\n");
        return 0;
    }
    constexpr const char* names[] = {
        "Vitreo_ShellFolder_QueryInterface", "Vitreo_ShellFolder_AddRef",
        "Vitreo_ShellFolder_Release", "Vitreo_ShellFolder_ParseDisplayName",
        "Vitreo_ShellFolder_EnumObjects", "Vitreo_ShellFolder_BindToObject",
        "Vitreo_ShellFolder_BindToStorage", "Vitreo_ShellFolder_CompareIDs",
        "Vitreo_ShellFolder_CreateViewObject", "Vitreo_ShellFolder_GetAttributesOf",
        "Vitreo_ShellFolder_GetUIObjectOf", "Vitreo_ShellFolder_GetDisplayNameOf",
        "Vitreo_ShellFolder_SetNameOf"
    };

    const u32 ptr = is64 ? 8u : 4u;
    GuestAddr object = alloc_shell_memory(m_memory, ptr + 13 * ptr);
    if (object == 0) return 0;
    if (!write_shell_vtable(m_memory, *m_thunk_registry, object, is64, names,
                            std::size(names))) {
        (void)m_memory.unmap_region(object, 0x1000);
        return 0;
    }
    m_shell_folders.emplace(object, FolderState{path, 1});
    m_shell_allocations[object] = 0x1000;
    VITREO_TRACE("[shell32] create_shell_folder: path='%s' iface=0x%llx\n",
                 path.c_str(), static_cast<unsigned long long>(object));
    return object;
}

GuestAddr ShellPathManager::create_shell_enumerator(std::vector<std::string> paths,
                                                    bool is64) {
    std::lock_guard lock(m_shell_allocation_mutex);
    if (m_thunk_registry == nullptr) return 0;
    constexpr const char* names[] = {
        "Vitreo_EnumIDList_QueryInterface", "Vitreo_EnumIDList_AddRef",
        "Vitreo_EnumIDList_Release", "Vitreo_EnumIDList_Next",
        "Vitreo_EnumIDList_Skip", "Vitreo_EnumIDList_Reset",
        "Vitreo_EnumIDList_Clone"
    };
    const u32 ptr = is64 ? 8u : 4u;
    GuestAddr object = alloc_shell_memory(m_memory, ptr + 7 * ptr);
    if (object == 0) return 0;
    if (!write_shell_vtable(m_memory, *m_thunk_registry, object, is64, names,
                            std::size(names))) {
        (void)m_memory.unmap_region(object, 0x1000);
        return 0;
    }
    m_shell_enumerators.emplace(object, EnumState{std::move(paths), 0, 1});
    m_shell_allocations[object] = 0x1000;
    return object;
}

GuestAddr ShellPathManager::create_shell_malloc(bool is64) {
    std::lock_guard lock(m_shell_allocation_mutex);
    if (m_thunk_registry == nullptr) return 0;
    constexpr const char* names[] = {
        "Vitreo_ShellMalloc_QueryInterface", "Vitreo_ShellMalloc_AddRef",
        "Vitreo_ShellMalloc_Release", "Vitreo_ShellMalloc_Alloc",
        "Vitreo_ShellMalloc_Realloc", "Vitreo_ShellMalloc_Free",
        "Vitreo_ShellMalloc_GetSize", "Vitreo_ShellMalloc_DidAlloc",
        "Vitreo_ShellMalloc_HeapMinimize"
    };
    const u32 ptr = is64 ? 8u : 4u;
    GuestAddr object = alloc_shell_memory(m_memory, ptr + 9 * ptr);
    if (object == 0) return 0;
    if (!write_shell_vtable(m_memory, *m_thunk_registry, object, is64, names,
                            std::size(names))) {
        (void)m_memory.unmap_region(object, 0x1000);
        return 0;
    }
    m_shell_allocations[object] = 0x1000;
    return object;
}

void ShellPathManager::sh_get_desktop_folder(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr output = m.arg_ptr(0);
    if (output == 0) { m.set_return(kEPointer); return; }
    if (m_desktop_folder == 0) m_desktop_folder = create_shell_folder("", m.cpu_is_64bit());
    if (m_desktop_folder == 0) {
        (void)m.write_ptr(output, 0);
        m.set_return(kEOutOfMemory);
        return;
    }
    ++m_shell_folders[m_desktop_folder].refs;
    (void)m.write_ptr(output, m_desktop_folder);
    VITREO_TRACE("[shell32] SHGetDesktopFolder: iface=0x%llx refs=%u\n",
                 static_cast<unsigned long long>(m_desktop_folder),
                 m_shell_folders[m_desktop_folder].refs);
    m.set_return(kSOk);
}

// HRESULT SHBindToParent(PCIDLIST_ABSOLUTE pidl, REFIID riid, void** ppv,
//                        PCUITEMID_CHILD* ppidlLast) (Learn). Measured
// (gimp_misc_probe, x86 = x64): *ppv and *ppidlLast are cleared first; a
// NULL pidl is E_INVALIDARG; the desktop (empty) pidl binds to the desktop
// folder with *ppidlLast = pidl itself; otherwise the folder holding the
// last item, *ppidlLast pointing at that item inside pidl; an interface the
// folder does not have is E_FAIL with *ppv NULL.
void ShellPathManager::sh_bind_to_parent(Marshaler& m) {
    const GuestAddr pidl = m.arg_ptr(0), iid = m.arg_ptr(1), ppv = m.arg_ptr(2), last_out = m.arg_ptr(3);
    if (ppv != 0) (void)m.write_ptr(ppv, 0);
    if (last_out != 0) (void)m.write_ptr(last_out, 0);
    if (pidl == 0 || ppv == 0) { m.set_return(hr::E_INVALIDARG); return; }
    // Walk the items: the last one, and how many bytes precede it.
    GuestAddr at = pidl, last = pidl;
    for (u32 guard = 0; guard < 65536; ++guard) {
        const u16 cb = m.read_u16(at).value_or(0);
        if (cb == 0) break;
        last = at;
        at += cb;
    }
    GuestAddr folder = 0;
    {
        std::lock_guard lock(m_shell_allocation_mutex);
        if (last == pidl) {
            if (m_desktop_folder == 0) m_desktop_folder = create_shell_folder("", m.cpu_is_64bit());
            folder = m_desktop_folder;
            if (folder != 0) ++m_shell_folders[folder].refs;
        } else {
            // The parent is the items before the last one.
            const u32 parent_size = static_cast<u32>(last - pidl);
            const GuestAddr parent = m_task_memory.allocate(parent_size + 2);
            if (parent == 0) { m.set_return(kEOutOfMemory); return; }
            std::vector<Byte> bytes(parent_size);
            (void)m_memory.read_bytes(pidl, bytes.data(), bytes.size());
            (void)m_memory.write_bytes(parent, bytes.data(), bytes.size());
            (void)m_memory.write_u16(parent + parent_size, 0);
            std::string path;
            const bool known = pidl_path(parent, path);
            m_task_memory.free(parent);
            if (!known) { m.set_return(hr::E_INVALIDARG); return; }
            folder = create_shell_folder(path, m.cpu_is_64bit());
        }
    }
    if (folder == 0) { m.set_return(kEOutOfMemory); return; }
    if (!shell_iid_matches(m, iid, 0) && !shell_iid_matches(m, iid, 0x000214E6)) {
        std::lock_guard lock(m_shell_allocation_mutex);
        auto it = m_shell_folders.find(folder);
        if (it != m_shell_folders.end() && it->second.refs > 0) --it->second.refs;
        m.set_return(0x80004005u);  // E_FAIL ("SHBindToParent badiid")
        return;
    }
    (void)m.write_ptr(ppv, folder);
    if (last_out != 0) (void)m.write_ptr(last_out, last);
    m.set_return(kSOk);
}

void ShellPathManager::sh_get_malloc(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr output = m.arg_ptr(0);
    if (output == 0) { m.set_return(kEPointer); return; }
    if (m_shell_malloc == 0) m_shell_malloc = create_shell_malloc(m.cpu_is_64bit());
    (void)m.write_ptr(output, m_shell_malloc);
    VITREO_TRACE("[shell32] SHGetMalloc: iface=0x%llx\n",
                 static_cast<unsigned long long>(m_shell_malloc));
    m.set_return(m_shell_malloc ? kSOk : kEOutOfMemory);
}

void ShellPathManager::shell_folder_query_interface(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr self = m.arg_ptr(0), iid = m.arg_ptr(1), output = m.arg_ptr(2);
    auto it = m_shell_folders.find(self);
    if (output == 0) { m.set_return(kEPointer); return; }
    (void)m.write_ptr(output, 0);
    if (it == m_shell_folders.end() ||
        (!shell_iid_matches(m, iid, 0) && !shell_iid_matches(m, iid, 0x000214E6))) {
        m.set_return(kENoInterface);
        return;
    }
    ++it->second.refs;
    (void)m.write_ptr(output, self);
    m.set_return(kSOk);
}

void ShellPathManager::shell_folder_add_ref(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_folders.find(m.arg_ptr(0));
    m.set_return(it == m_shell_folders.end() ? 0 : ++it->second.refs);
}

void ShellPathManager::shell_folder_release(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr self = m.arg_ptr(0);
    auto it = m_shell_folders.find(self);
    if (it == m_shell_folders.end()) { m.set_return(0); return; }
    u32 refs = --it->second.refs;
    if (refs == 0) {
        m_shell_folders.erase(it);
        if (self == m_desktop_folder) m_desktop_folder = 0;
        auto allocation = m_shell_allocations.find(self);
        if (allocation != m_shell_allocations.end()) {
            (void)m_memory.unmap_region(self, allocation->second);
            m_shell_allocations.erase(allocation);
        }
    }
    m.set_return(refs);
}

void ShellPathManager::shell_folder_enum_objects(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr self = m.arg_ptr(0), output = m.arg_ptr(3);
    auto folder = m_shell_folders.find(self);
    if (output == 0) { m.set_return(kEPointer); return; }
    (void)m.write_ptr(output, 0);
    if (folder == m_shell_folders.end()) { m.set_return(hr::E_INVALIDARG); return; }

    std::vector<std::string> paths;
    if (folder->second.path.empty()) {
        paths.emplace_back("shell:Drives");
    } else if (folder->second.path == "shell:Drives") {
        for (const char drive : {'C', 'D'}) {
            std::string root = std::string(1, drive) + ":\\";
            if (m_vfs.list_dir(root).is_ok()) paths.push_back(std::move(root));
        }
    } else {
        auto listing = m_vfs.list_dir(folder->second.path);
        if (listing.is_err()) { m.set_return(hr::E_FAIL); return; }
        for (const auto& entry : listing.value()) {
            if (!capsule::has_attribute(entry.info.attributes, capsule::FileAttributes::Directory)) continue;
            std::string child = folder->second.path;
            if (!child.empty() && child.back() != '\\') child.push_back('\\');
            child += entry.name;
            paths.push_back(std::move(child));
        }
        std::sort(paths.begin(), paths.end(), [](const auto& left, const auto& right) {
            return shell_leaf_name(left) < shell_leaf_name(right);
        });
    }

    GuestAddr enumerator = create_shell_enumerator(std::move(paths), m.cpu_is_64bit());
    if (enumerator == 0) { m.set_return(kEOutOfMemory); return; }
    VITREO_TRACE("[shell32] IShellFolder::EnumObjects: folder='%s' count=%zu enum=0x%llx\n",
                 folder->second.path.c_str(), m_shell_enumerators[enumerator].paths.size(),
                 static_cast<unsigned long long>(enumerator));
    (void)m.write_ptr(output, enumerator);
    m.set_return(kSOk);
}

void ShellPathManager::shell_folder_bind_to_object(Marshaler& m) {
    std::string path;
    GuestAddr output = m.arg_ptr(4);
    if (output == 0) { m.set_return(kEPointer); return; }
    (void)m.write_ptr(output, 0);
    if (!pidl_path(m.arg_ptr(1), path)) { m.set_return(hr::E_INVALIDARG); return; }
    GuestAddr folder = create_shell_folder(path, m.cpu_is_64bit());
    if (folder == 0) { m.set_return(kEOutOfMemory); return; }
    (void)m.write_ptr(output, folder);
    m.set_return(kSOk);
}

void ShellPathManager::shell_folder_compare_ids(Marshaler& m) {
    std::string left, right;
    if (!pidl_path(m.arg_ptr(2), left) || !pidl_path(m.arg_ptr(3), right)) {
        m.set_return(hr::E_INVALIDARG);
        return;
    }
    std::transform(left.begin(), left.end(), left.begin(), [](unsigned char c) { return std::tolower(c); });
    std::transform(right.begin(), right.end(), right.begin(), [](unsigned char c) { return std::tolower(c); });
    const i16 order = left < right ? -1 : (left > right ? 1 : 0);
    m.set_return(static_cast<u16>(order));
}

void ShellPathManager::shell_folder_get_attributes(Marshaler& m) {
    const u32 count = static_cast<u32>(m.arg(1));
    GuestAddr pidls = m.arg_ptr(2), attributes_ptr = m.arg_ptr(3);
    if (count == 0 || pidls == 0 || attributes_ptr == 0) {
        m.set_return(hr::E_INVALIDARG);
        return;
    }
    u32 actual = kSfgaoFolder | kSfgaoFileSystem | kSfgaoHasSubfolder;
    for (u32 index = 0; index < count; ++index) {
        auto pidl = m.read_ptr(pidls + index * (m.cpu_is_64bit() ? 8u : 4u));
        std::string ignored;
        if (pidl.is_err() || !pidl_path(pidl.value(), ignored)) {
            m.set_return(hr::E_INVALIDARG);
            return;
        }
    }
    auto requested = m.read_u32(attributes_ptr);
    if (requested.is_err()) { m.set_return(kEPointer); return; }
    (void)m.write_u32(attributes_ptr, requested.value() == 0 ? actual : requested.value() & actual);
    m.set_return(kSOk);
}

void ShellPathManager::shell_folder_get_display_name(Marshaler& m) {
    std::string path;
    GuestAddr output = m.arg_ptr(3);
    if (output == 0) { m.set_return(kEPointer); return; }
    if (!pidl_path(m.arg_ptr(1), path)) { m.set_return(hr::E_INVALIDARG); return; }
    constexpr u32 kShgdnForParsing = 0x8000;
    const std::string name = (static_cast<u32>(m.arg(2)) & kShgdnForParsing) != 0
                                 ? path
                                 : shell_leaf_name(path);
    (void)m.write_u32(output, 2); // STRRET_CSTR
    std::vector<Byte> buffer(260, 0);
    std::memcpy(buffer.data(), name.data(), std::min<usize>(name.size(), buffer.size() - 1));
    // STRRET's union holds a pointer, so it starts at +8 on x64 (+4 on x86).
    (void)m.memory().write_bytes(output + (m.cpu_is_64bit() ? 8u : 4u),
                                 buffer.data(), buffer.size());
    m.set_return(kSOk);
}

void ShellPathManager::enum_id_list_query_interface(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr self = m.arg_ptr(0), iid = m.arg_ptr(1), output = m.arg_ptr(2);
    auto it = m_shell_enumerators.find(self);
    if (output == 0) { m.set_return(kEPointer); return; }
    (void)m.write_ptr(output, 0);
    if (it == m_shell_enumerators.end() ||
        (!shell_iid_matches(m, iid, 0) && !shell_iid_matches(m, iid, 0x000214F2))) {
        m.set_return(kENoInterface);
        return;
    }
    ++it->second.refs;
    (void)m.write_ptr(output, self);
    m.set_return(kSOk);
}

void ShellPathManager::enum_id_list_add_ref(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_enumerators.find(m.arg_ptr(0));
    m.set_return(it == m_shell_enumerators.end() ? 0 : ++it->second.refs);
}

void ShellPathManager::enum_id_list_release(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr self = m.arg_ptr(0);
    auto it = m_shell_enumerators.find(self);
    if (it == m_shell_enumerators.end()) { m.set_return(0); return; }
    u32 refs = --it->second.refs;
    if (refs == 0) {
        m_shell_enumerators.erase(it);
        auto allocation = m_shell_allocations.find(self);
        if (allocation != m_shell_allocations.end()) {
            (void)m_memory.unmap_region(self, allocation->second);
            m_shell_allocations.erase(allocation);
        }
    }
    m.set_return(refs);
}

void ShellPathManager::enum_id_list_next(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_enumerators.find(m.arg_ptr(0));
    u32 requested = static_cast<u32>(m.arg(1));
    GuestAddr output = m.arg_ptr(2), fetched_ptr = m.arg_ptr(3);
    if (it == m_shell_enumerators.end() || output == 0 || (requested > 1 && fetched_ptr == 0)) {
        m.set_return(hr::E_INVALIDARG);
        return;
    }
    u32 fetched = 0;
    while (fetched < requested && it->second.cursor < it->second.paths.size()) {
        GuestAddr pidl = create_pidl(it->second.paths[it->second.cursor++]);
        if (pidl == 0) break;
        (void)m.write_ptr(output + fetched * (m.cpu_is_64bit() ? 8u : 4u), pidl);
        ++fetched;
    }
    if (fetched_ptr) (void)m.write_u32(fetched_ptr, fetched);
    VITREO_TRACE("[shell32] IEnumIDList::Next: requested=%u fetched=%u cursor=%zu/%zu\n",
                 requested, fetched, it->second.cursor, it->second.paths.size());
    m.set_return(fetched == requested ? kSOk : kSFalse);
}

void ShellPathManager::enum_id_list_skip(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_enumerators.find(m.arg_ptr(0));
    if (it == m_shell_enumerators.end()) { m.set_return(hr::E_INVALIDARG); return; }
    const usize requested = static_cast<usize>(m.arg(1));
    const usize available = it->second.paths.size() - it->second.cursor;
    it->second.cursor += std::min(requested, available);
    m.set_return(requested <= available ? kSOk : kSFalse);
}

void ShellPathManager::enum_id_list_reset(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_enumerators.find(m.arg_ptr(0));
    if (it == m_shell_enumerators.end()) { m.set_return(hr::E_INVALIDARG); return; }
    it->second.cursor = 0;
    m.set_return(kSOk);
}

void ShellPathManager::enum_id_list_clone(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    auto it = m_shell_enumerators.find(m.arg_ptr(0));
    GuestAddr output = m.arg_ptr(1);
    if (it == m_shell_enumerators.end() || output == 0) { m.set_return(hr::E_INVALIDARG); return; }
    const usize cursor = it->second.cursor;
    GuestAddr clone = create_shell_enumerator(it->second.paths, m.cpu_is_64bit());
    if (clone == 0) { m.set_return(kEOutOfMemory); return; }
    m_shell_enumerators[clone].cursor = cursor;
    (void)m.write_ptr(output, clone);
    m.set_return(kSOk);
}

void ShellPathManager::shell_malloc_query_interface(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    GuestAddr iid = m.arg_ptr(1), output = m.arg_ptr(2);
    if (output == 0) { m.set_return(kEPointer); return; }
    (void)m.write_ptr(output, 0);
    if (!shell_iid_matches(m, iid, 0) && !shell_iid_matches(m, iid, 2)) {
        m.set_return(kENoInterface);
        return;
    }
    (void)m.write_ptr(output, m_shell_malloc);
    m.set_return(kSOk);
}
void ShellPathManager::shell_malloc_add_ref(Marshaler& m) { (void)m.arg(0); m.set_return(2); }
void ShellPathManager::shell_malloc_release(Marshaler& m) { (void)m.arg(0); m.set_return(1); }

// SHGetMalloc's IMalloc is the COM task allocator (Learn: "the Shell's
// allocator ... is the same as CoGetMalloc"), so blocks cross freely between
// IMalloc, SHFree, ILFree and CoTaskMemFree. SIZE_T args are pointer-width.
void ShellPathManager::shell_malloc_alloc(Marshaler& m) {
    m.set_return(m_task_memory.allocate(m.arg(1)));
}

void ShellPathManager::shell_malloc_realloc(Marshaler& m) {
    std::lock_guard lock(m_shell_allocation_mutex);
    const GuestAddr old = m.arg_ptr(1);
    const u64 size = m.arg(2);
    if (old != 0 && size == 0) m_pidl_paths.erase(old);
    const GuestAddr moved = m_task_memory.reallocate(old, size);
    if (moved != 0 && moved != old) {
        auto path = m_pidl_paths.find(old);
        if (path != m_pidl_paths.end()) {
            auto saved = std::move(path->second);
            m_pidl_paths.erase(path);
            m_pidl_paths[moved] = std::move(saved);
        }
    }
    m.set_return(moved);
}

void ShellPathManager::shell_malloc_free(Marshaler& m) {
    sh_free(m.arg_ptr(1));
    m.set_return(0);
}

void ShellPathManager::shell_malloc_get_size(Marshaler& m) {
    // IMalloc::GetSize returns SIZE_T -1 for a block this allocator did not
    // hand out.
    const auto size = m_task_memory.allocation_size(m.arg_ptr(1));
    m.set_return(size ? *size : (m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFull));
}
void ShellPathManager::shell_malloc_did_alloc(Marshaler& m) {
    // 1 = allocated here, 0 = not; -1 is reserved for "cannot tell".
    const GuestAddr block = m.arg_ptr(1);
    m.set_return(block != 0 && m_task_memory.owns(block) ? 1 : 0);
}
void ShellPathManager::shell_malloc_heap_minimize(Marshaler& m) { (void)m.arg(0); m.set_return(0); }

} // namespace vitreo::winapi::shell32
