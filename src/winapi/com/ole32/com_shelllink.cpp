// SPDX-License-Identifier: LGPL-2.1-only
/// @file com_shelllink.cpp
/// @brief IShellLink, IPersistFile and IPropertyStore objects (CLSID_ShellLink).
///
/// IPropertyStore behaviour and the PropertyStoreDataBlock bytes are measured:
/// tools/oracle_probe/shelllink_propstore_probe.c ->
/// shelllink_propstore_probe{32,64}.expected. The getters, dirty state,
/// IPersistFile / IPersistStream Load and Save are measured by
/// tools/oracle_probe/shelllink_load_probe.c ->
/// shelllink_load_probe{32,64}.expected; the .lnk format itself is
/// [MS-SHLLINK] (shell_link_format.cpp).

#include "com_core.hpp"
#include "ole_guid_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/vfs.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "com_core_internal.hpp"
#include "com_wasapi_internal.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "shell_link_format.hpp"
#include <vitreo/com_iids.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include <unistd.h>

namespace vitreo::winapi::inline ole32 {

namespace {

[[nodiscard]] bool ensure_parent_dirs(capsule::Vfs& vfs, const std::string& win_path) {
    auto parsed = capsule::parse_windows_path(win_path);
    if (!parsed.drive_letter) {
        return false;
    }
    std::string rel = parsed.relative_path;
    auto slash = rel.find_last_of('/');
    if (slash == std::string::npos) {
        return true;
    }
    rel = rel.substr(0, slash);

    std::string accum;
    usize start = 0;
    while (start <= rel.size()) {
        usize next = rel.find('/', start);
        std::string part = (next == std::string::npos)
            ? rel.substr(start)
            : rel.substr(start, next - start);
        if (!part.empty()) {
            if (!accum.empty()) accum.push_back('\\');
            accum += part;
            std::string cur = std::string(1, capsule::normalize_drive_letter(parsed.drive_letter)) + ":\\" + accum;
            auto r = vfs.create_dir(cur);
            if (r.is_err() && r.error() != capsule::VfsError::PathAlreadyExists) {
                return false;
            }
        }
        if (next == std::string::npos) {
            break;
        }
        start = next + 1;
    }
    return true;
}

} // namespace

namespace {

// SDK winerror.h.
constexpr u32 kE_ACCESSDENIED = 0x80070005u;
constexpr u32 kE_FILE_NOT_FOUND = 0x80070002u;   // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
constexpr u32 kE_PATH_NOT_FOUND = 0x80070003u;   // HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)
constexpr u32 kE_INSUFFICIENT_BUFFER = 0x8007007Au;  // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
/// IPersistStream::GetSizeMax (measured: 16384 for a 1,881-byte link).
constexpr u64 kStreamSizeMax = 16384;

void report_once(const std::string& what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.push_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!ShellLink: %s\n", what.c_str());
}

u32 vfs_error_hresult(capsule::VfsError e) {
    switch (e) {
    case capsule::VfsError::FileNotFound: return kE_FILE_NOT_FOUND;
    case capsule::VfsError::PathNotFound: return kE_PATH_NOT_FOUND;
    case capsule::VfsError::AccessDenied:
    case capsule::VfsError::NotAFile:
    case capsule::VfsError::SharingViolation: return kE_ACCESSDENIED;
    default: return E_FAIL;
    }
}

/// The target's file-system facts, if it exists.
shell_link::TargetFacts target_facts(capsule::Vfs* vfs, const std::string& path) {
    shell_link::TargetFacts f;
    if (vfs == nullptr || path.empty()) return f;
    auto info = vfs->stat(path);
    if (info.is_err()) return f;
    f.exists = true;
    f.attributes = static_cast<u32>(info.value().attributes);
    f.directory = (f.attributes & 0x10u) != 0;
    f.creation_time = info.value().creation_time;
    f.access_time = info.value().last_access_time;
    f.write_time = info.value().last_write_time;
    f.size = info.value().size;
    return f;
}

}  // namespace

u32 ComCoreManager::shelllink_query_interface(Marshaler& m) {
    std::lock_guard lock(m_shell_links_mutex);
    const GuestAddr this_ptr = m.arg_ptr(0);
    const GuestAddr riid_ptr = m.arg_ptr(1);
    const GuestAddr ppv_ptr = m.arg_ptr(2);
    if (riid_ptr == 0 || ppv_ptr == 0) return com::E_INVALIDARG;
    auto it = m_iface_to_shelllink.find(this_ptr);
    if (it == m_iface_to_shelllink.end()) return E_NOINTERFACE;
    auto sid = it->second.shell_link_id;
    auto st_it = m_shell_links.find(sid);
    if (st_it == m_shell_links.end()) return E_NOINTERFACE;
    auto iid_r = m.read_struct<Guid>(riid_ptr);
    if (iid_r.is_err()) return com::E_INVALIDARG;
    const Guid& iid = iid_r.value();
    ipc::ipc_log("ShellLink QueryInterface this=0x%llx iid=%s",
                 static_cast<unsigned long long>(this_ptr),
                 format_guid(iid).c_str());

    GuestAddr out = 0;
    if (guid_equal(iid, IID_IUNKNOWN) || guid_equal(iid, IID_ISHELLLINKW)) {
        out = st_it->second.unicode_iface;
    } else if (guid_equal(iid, IID_ISHELLLINKA)) {
        out = st_it->second.ansi_iface;
    } else if (guid_equal(iid, IID_IPERSISTFILE)) {
        out = st_it->second.persist_iface;
    } else if (guid_equal(iid, IID_IPROPERTYSTORE)) {
        out = st_it->second.propstore_iface;
    } else if (guid_equal(iid, kIID_IPersistStream)) {
        out = st_it->second.persist_stream_iface;
    } else {
        (void)m.write_ptr(ppv_ptr, 0);
        return E_NOINTERFACE;
    }
    st_it->second.ref_count++;
    if (m.write_ptr(ppv_ptr, out).is_err()) {
        return com::E_INVALIDARG;
    }
    ipc::ipc_log("ShellLink QueryInterface -> 0x%llx",
                 static_cast<unsigned long long>(out));
    return com::S_OK;
}

u32 ComCoreManager::shelllink_add_ref(Marshaler& m) {
    std::lock_guard lock(m_shell_links_mutex);
    auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
    if (it == m_iface_to_shelllink.end()) return 1;
    auto& st = m_shell_links[it->second.shell_link_id];
    st.ref_count++;
    return st.ref_count;
}

u32 ComCoreManager::shelllink_release(Marshaler& m) {
    std::vector<ShellLinkState::Property> props;
    u32 rc = 0;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto fit = m_iface_to_shelllink.find(m.arg_ptr(0));
        if (fit == m_iface_to_shelllink.end()) return 0;
        u32 sid = fit->second.shell_link_id;
        auto sit = m_shell_links.find(sid);
        if (sit == m_shell_links.end()) return 0;
        if (sit->second.ref_count > 0) sit->second.ref_count--;
        rc = sit->second.ref_count;
        if (rc == 0) {
            m_iface_to_shelllink.erase(sit->second.ansi_iface);
            m_iface_to_shelllink.erase(sit->second.unicode_iface);
            m_iface_to_shelllink.erase(sit->second.persist_iface);
            m_iface_to_shelllink.erase(sit->second.propstore_iface);
            m_iface_to_shelllink.erase(sit->second.persist_stream_iface);
            props = std::move(sit->second.properties);
            m_shell_links.erase(sit);
        }
    }
    for (const auto& prop : props) {
        (void)prop_variant_clear_at(m, prop.value);
        co_task_mem_free_guest(prop.value);
    }
    ipc::ipc_log("ShellLink Release this=0x%llx -> %u",
                 static_cast<unsigned long long>(m.arg_ptr(0)), rc);
    return rc;
}

bool ComCoreManager::read_shelllink_string(
    Marshaler& m,
    const ShellLinkInterfaceBinding& binding,
    GuestAddr string_ptr,
    std::string& value) const {
    if (binding.kind != ShellLinkInterfaceKind::Ansi &&
        binding.kind != ShellLinkInterfaceKind::Unicode) {
        return false;
    }
    if (binding.kind == ShellLinkInterfaceKind::Ansi) {
        // IShellLinkA strings are in the ANSI code page.
        auto narrow = m.read_ansi_string(string_ptr);
        if (narrow.is_err()) return false;
        const std::string& bytes = narrow.value();
        std::vector<u16> wide(bytes.size() * 2 + 2);
        const auto r = codepage::multi_byte_to_wide(
            codepage::kCpAcp, 0, reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
            wide.data(), wide.size());
        wide.resize(r.count);
        value = wide.empty() ? std::string() : utf16_to_utf8(wide.data(), static_cast<int>(wide.size()));
        return true;
    }
    auto result = m.read_wide_string(string_ptr);
    if (result.is_err()) {
        return false;
    }
    value = std::move(result.value());
    return true;
}

namespace {

/// Write @p text into the caller's IShellLinkA/W buffer of @p cch characters
/// (truncated to cch - 1 plus NUL). Returns whether it fit; false also when
/// the buffer cannot be written.
bool write_link_string(Marshaler& m, bool ansi, GuestAddr buffer, usize cch,
                       const std::string& text, bool& fit) {
    std::vector<u16> wide = utf8_to_utf16(text);
    if (ansi) {
        std::vector<u8> narrow(wide.size() * 4 + 4);
        const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, wide.data(), wide.size(),
                                                    narrow.data(), narrow.size(), nullptr, false);
        narrow.resize(r.count);
        fit = narrow.size() < cch;
        const usize copy = std::min(narrow.size(), cch - 1);
        return (copy == 0 || m.memory().write_bytes(buffer, narrow.data(), copy).is_ok()) &&
               m.write_u8(buffer + copy, 0).is_ok();
    }
    fit = wide.size() < cch;
    const usize copy = std::min(wide.size(), cch - 1);
    for (usize i = 0; i < copy; ++i) {
        if (m.write_u16(buffer + i * 2u, wide[i]).is_err()) return false;
    }
    return m.write_u16(buffer + copy * 2u, 0).is_ok();
}

}  // namespace

#define VITREO_SHELLLINK_STATE_OR_RETURN(st_var, binding_var)                        \
    std::lock_guard lock(m_shell_links_mutex);                                       \
    auto binding_var = m_iface_to_shelllink.find(m.arg_ptr(0));                      \
    if (binding_var == m_iface_to_shelllink.end()) return com::E_INVALIDARG;         \
    auto st_var##_it = m_shell_links.find(binding_var->second.shell_link_id);         \
    if (st_var##_it == m_shell_links.end()) return com::E_INVALIDARG;                \
    ShellLinkState& st_var = st_var##_it->second

u32 ComCoreManager::shelllink_set_path(Marshaler& m) {
    std::lock_guard lock(m_shell_links_mutex);
    auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
    std::string value;
    if (it == m_iface_to_shelllink.end() ||
        !read_shelllink_string(m, it->second, m.arg_ptr(1), value)) {
        return com::E_INVALIDARG;
    }
    auto& st = m_shell_links[it->second.shell_link_id];
    st.target_path = std::move(value);
    st.dirty = true;
    ipc::ipc_log("ShellLink SetPath '%s'", st.target_path.c_str());
    return com::S_OK;
}

u32 ComCoreManager::shelllink_get_path(Marshaler& m) {
    // HRESULT GetPath(LPWSTR pszFile, int cch, WIN32_FIND_DATAW* pfd, DWORD fFlags)
    std::string target;
    bool ansi = false;
    u32 attrs = 0;
    u64 ctime = 0, atime = 0, wtime = 0, size = 0;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        if (binding->second.kind != ShellLinkInterfaceKind::Ansi &&
            binding->second.kind != ShellLinkInterfaceKind::Unicode) {
            return com::E_INVALIDARG;
        }
        ansi = binding->second.kind == ShellLinkInterfaceKind::Ansi;
        target = st.target_path;
        attrs = st.loaded_attributes;
        ctime = st.loaded_creation_time;
        atime = st.loaded_access_time;
        wtime = st.loaded_write_time;
        size = st.loaded_size;
    }
    const GuestAddr buffer = m.arg_ptr(1);
    const i32 cch = static_cast<i32>(m.arg(2));
    const GuestAddr find_data = m.arg_ptr(3);
    if (buffer == 0 || cch <= 0) return com::E_INVALIDARG;

    // WIN32_FIND_DATA{A,W} (minwinbase.h): 44 bytes of attributes / times /
    // sizes, then cFileName[MAX_PATH] and cAlternateFileName[14].
    const usize find_size = ansi ? 320u : 592u;
    if (find_data != 0) {
        // Measured: zeroed when the link has no target.
        std::vector<Byte> zeros(find_size, 0);
        (void)m.memory().write_bytes(find_data, zeros.data(), zeros.size());
    }
    if (target.empty()) {
        if (ansi) (void)m.write_u8(buffer, 0);
        else (void)m.write_u16(buffer, 0);
        return com::S_FALSE;
    }
    bool fit = true;
    if (!write_link_string(m, ansi, buffer, static_cast<usize>(cch), target, fit)) {
        return com::E_INVALIDARG;
    }
    if (find_data != 0) {
        // Measured: the target's current attributes, times, size and leaf
        // name; for a target that cannot be examined, the facts the link
        // recorded.
        const shell_link::TargetFacts live = target_facts(m_vfs, target);
        if (live.exists) {
            attrs = live.attributes;
            ctime = live.creation_time;
            atime = live.access_time;
            wtime = live.write_time;
            size = live.size;
        }
        (void)m.write_u32(find_data, attrs);
        (void)m.write_u64(find_data + 4, ctime);
        (void)m.write_u64(find_data + 12, atime);
        (void)m.write_u64(find_data + 20, wtime);
        (void)m.write_u32(find_data + 28, static_cast<u32>(size >> 32));
        (void)m.write_u32(find_data + 32, static_cast<u32>(size));
        const usize slash = target.find_last_of("\\/");
        const std::string leaf = slash == std::string::npos ? target : target.substr(slash + 1);
        bool leaf_fit = true;
        (void)write_link_string(m, ansi, find_data + 44, 260, leaf, leaf_fit);
    }
    ipc::ipc_log("ShellLink GetPath '%s'", target.c_str());
    // Measured: a buffer too small for the path keeps the truncated text and
    // fails with HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER).
    return fit ? com::S_OK : kE_INSUFFICIENT_BUFFER;
}

u32 ComCoreManager::shelllink_get_string(Marshaler& m, std::string ShellLinkState::* field,
                                         bool path_semantics) {
    std::string text;
    bool ansi = false;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        if (binding->second.kind != ShellLinkInterfaceKind::Ansi &&
            binding->second.kind != ShellLinkInterfaceKind::Unicode) {
            return com::E_INVALIDARG;
        }
        ansi = binding->second.kind == ShellLinkInterfaceKind::Ansi;
        text = st.*field;
    }
    const GuestAddr buffer = m.arg_ptr(1);
    const i32 cch = static_cast<i32>(m.arg(2));
    // Measured: cch 0 writes nothing and succeeds; a short buffer truncates
    // (cch - 1 characters + NUL) and still succeeds.
    if (cch == 0) return com::S_OK;
    if (buffer == 0 || cch < 0) return com::E_INVALIDARG;
    bool fit = true;
    if (!write_link_string(m, ansi, buffer, static_cast<usize>(cch), text, fit)) {
        return com::E_INVALIDARG;
    }
    (void)path_semantics;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_get_description(Marshaler& m) {
    return shelllink_get_string(m, &ShellLinkState::description, false);
}
u32 ComCoreManager::shelllink_get_working_directory(Marshaler& m) {
    return shelllink_get_string(m, &ShellLinkState::working_dir, true);
}
u32 ComCoreManager::shelllink_get_arguments(Marshaler& m) {
    return shelllink_get_string(m, &ShellLinkState::arguments, false);
}

u32 ComCoreManager::shelllink_get_icon_location(Marshaler& m) {
    // HRESULT GetIconLocation(LPWSTR pszIconPath, int cch, int* piIcon)
    i32 index = 0;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        (void)binding;
        index = st.icon_index;
    }
    const GuestAddr pi = m.arg_ptr(3);
    if (pi == 0) return com::E_INVALIDARG;
    const u32 hr = shelllink_get_string(m, &ShellLinkState::icon_path, true);
    if (hr == com::S_OK) (void)m.write_u32(pi, static_cast<u32>(index));
    return hr;
}

u32 ComCoreManager::shelllink_get_hotkey(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    (void)binding;
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_INVALIDARG;
    return m.write_u16(out, st.hotkey).is_ok() ? com::S_OK : com::E_INVALIDARG;
}

u32 ComCoreManager::shelllink_set_hotkey(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    (void)binding;
    st.hotkey = static_cast<u16>(m.arg(1));
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_get_show_cmd(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    (void)binding;
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_INVALIDARG;
    return m.write_u32(out, static_cast<u32>(st.show_cmd)).is_ok() ? com::S_OK : com::E_INVALIDARG;
}

u32 ComCoreManager::shelllink_get_idlist(Marshaler& m) {
    // HRESULT GetIDList(PIDLIST_ABSOLUTE* ppidl). Measured: S_FALSE with NULL
    // for a link without a target. The PIDL is shell32's for the target
    // (ILCreateFromPathW), so SHGetPathFromIDList and ILFree accept it.
    std::string target;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        (void)binding;
        target = st.target_path;
    }
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_INVALIDARG;
    (void)m.write_ptr(out, 0);
    if (target.empty()) return com::S_FALSE;
    const std::vector<u16> wide = utf8_to_utf16(target);
    const GuestAddr text = co_task_mem_alloc_guest((wide.size() + 1) * 2);
    if (text == 0) return E_OUTOFMEMORY;
    for (usize i = 0; i <= wide.size(); ++i) {
        (void)m.write_u16(text + i * 2, i < wide.size() ? wide[i] : 0);
    }
    const GuestAddr pidl = static_cast<GuestAddr>(
        call_guest_export(m, "shell32.dll", "ILCreateFromPathW", {text}));
    co_task_mem_free_guest(text);
    if (pidl == 0) {
        // Vitreo's shell namespace describes existing items only; Windows
        // keeps the link's stored IDList for a target that is gone.
        report_once("GetIDList for a target that does not exist");
        return E_FAIL;
    }
    (void)m.write_ptr(out, pidl);
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_idlist(Marshaler& m) {
    // HRESULT SetIDList(PCIDLIST_ABSOLUTE pidl): the target becomes the item
    // the PIDL names (shell32's SHGetPathFromIDListW).
    const GuestAddr pidl = m.arg_ptr(1);
    if (pidl == 0) return com::E_INVALIDARG;
    const GuestAddr buffer = co_task_mem_alloc_guest(260 * 2);
    if (buffer == 0) return E_OUTOFMEMORY;
    (void)m.write_u16(buffer, 0);
    const u64 ok = call_guest_export(m, "shell32.dll", "SHGetPathFromIDListW", {pidl, buffer});
    auto path = m.read_wide_string(buffer, 260);
    co_task_mem_free_guest(buffer);
    if ((ok & 0xFFFFFFFFu) == 0 || path.is_err() || path.value().empty()) {
        report_once("SetIDList for an item that is not a file-system path");
        return E_FAIL;
    }
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    (void)binding;
    st.target_path = path.value();
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_relative_path(Marshaler& m) {
    // HRESULT SetRelativePath(LPCWSTR pszPathRel, DWORD dwReserved)
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    std::string value;
    if (!read_shelllink_string(m, binding->second, m.arg_ptr(1), value)) return com::E_INVALIDARG;
    st.relative_hint = std::move(value);
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_resolve(Marshaler& m) {
    // HRESULT Resolve(HWND hwnd, DWORD fFlags). Measured (SLR_NO_UI |
    // SLR_NOSEARCH | SLR_NOTRACK | SLR_NOUPDATE): S_OK for an existing target
    // and for a link without one, S_FALSE for a target that is not there.
    // Vitreo has no link-tracking service and no search, so every flag
    // combination resolves the same way, without UI.
    std::string target;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        (void)binding;
        target = st.target_path;
    }
    if (target.empty()) return com::S_OK;
    return target_facts(m_vfs, target).exists ? com::S_OK : com::S_FALSE;
}

u32 ComCoreManager::shelllink_set_arguments(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    std::string value;
    if (!read_shelllink_string(m, binding->second, m.arg_ptr(1), value)) return com::E_INVALIDARG;
    st.arguments = std::move(value);
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_working_directory(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    std::string value;
    if (!read_shelllink_string(m, binding->second, m.arg_ptr(1), value)) return com::E_INVALIDARG;
    st.working_dir = std::move(value);
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_description(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    std::string value;
    if (!read_shelllink_string(m, binding->second, m.arg_ptr(1), value)) return com::E_INVALIDARG;
    st.description = std::move(value);
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_icon_location(Marshaler& m) {
    // HRESULT SetIconLocation(LPCWSTR pszIconPath, int iIcon)
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    std::string value;
    if (!read_shelllink_string(m, binding->second, m.arg_ptr(1), value)) return com::E_INVALIDARG;
    st.icon_path = std::move(value);
    st.icon_index = static_cast<i32>(m.arg(2));
    st.dirty = true;
    return com::S_OK;
}

u32 ComCoreManager::shelllink_set_show_cmd(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    if (binding->second.kind == ShellLinkInterfaceKind::PersistFile) return com::E_INVALIDARG;
    st.show_cmd = static_cast<i32>(m.arg(1));
    st.dirty = true;
    return com::S_OK;
}

std::vector<u8> ComCoreManager::shelllink_serialize(Marshaler& m, const ShellLinkState& st,
                                                    const std::string& link_path) {
    shell_link::LinkData data;
    data.target = st.target_path;
    data.facts = target_facts(m_vfs, st.target_path);
    data.icon_index = st.icon_index;
    data.show_cmd = st.show_cmd == 0 ? 1u : static_cast<u32>(st.show_cmd);
    data.hotkey = st.hotkey;
    data.description = st.description;
    data.working_dir = st.working_dir;
    data.arguments = st.arguments;
    data.icon_location = st.icon_path;
    const std::vector<u8> props = shelllink_property_block(m, st.properties);
    if (props.size() > 8) data.property_storage.assign(props.begin() + 8, props.end());
    std::string unresolved;
    std::vector<u8> bytes = shell_link::write_link(data, link_path, unresolved);
    if (!unresolved.empty()) report_once("IPersistFile::Save: " + unresolved);
    return bytes;
}

void ComCoreManager::shelllink_apply_loaded(Marshaler& m, u32 sid,
                                            const shell_link::LinkData& loaded) {
    std::vector<ShellLinkState::Property> fresh = shelllink_load_properties(m, loaded.property_storage);
    std::vector<ShellLinkState::Property> old;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_shell_links.find(sid);
        if (it == m_shell_links.end()) {
            old = std::move(fresh);
        } else {
            ShellLinkState& st = it->second;
            st.target_path = loaded.target;
            st.description = loaded.description;
            st.working_dir = loaded.working_dir;
            st.arguments = loaded.arguments;
            st.icon_path = loaded.icon_location;
            st.icon_index = loaded.icon_index;
            st.show_cmd = static_cast<i32>(loaded.show_cmd);
            st.hotkey = loaded.hotkey;
            st.relative_hint = loaded.relative_path;
            st.loaded_attributes = loaded.facts.attributes;
            st.loaded_creation_time = loaded.facts.creation_time;
            st.loaded_access_time = loaded.facts.access_time;
            st.loaded_write_time = loaded.facts.write_time;
            st.loaded_size = loaded.facts.size;
            st.dirty = false;  // measured: IsDirty S_FALSE after Load
            old = std::move(st.properties);
            st.properties = std::move(fresh);
        }
    }
    for (const auto& prop : old) {
        (void)prop_variant_clear_at(m, prop.value);
        co_task_mem_free_guest(prop.value);
    }
}

u32 ComCoreManager::shelllink_persist_save(Marshaler& m) {
    // HRESULT Save(LPCOLESTR pszFileName, BOOL fRemember)
    ShellLinkState st;
    u32 sid = 0;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
        if (it == m_iface_to_shelllink.end()) return com::E_INVALIDARG;
        sid = it->second.shell_link_id;
        auto state = m_shell_links.find(sid);
        if (state == m_shell_links.end()) return com::E_INVALIDARG;
        st = state->second;
    }
    const GuestAddr name_ptr = m.arg_ptr(1);
    const bool remember = static_cast<u32>(m.arg(2)) != 0;
    std::string save_path;
    if (name_ptr == 0) {
        // Learn: NULL saves to the current file (measured S_OK after Load).
        save_path = st.cur_file;
    } else {
        auto path_r = m.read_wide_string(name_ptr);
        if (path_r.is_ok()) save_path = path_r.value();
    }
    if (save_path.empty() || m_vfs == nullptr) {
        VITREO_TRACE("[ole32] IPersistFile::Save invalid args\n");
        return com::E_INVALIDARG;
    }
    ipc::ipc_log("ShellLink IPersistFile::Save '%s'", save_path.c_str());
    if (!ensure_parent_dirs(*m_vfs, save_path)) {
        VITREO_TRACE("[ole32] IPersistFile::Save ensure_parent_dirs failed: %s\n", save_path.c_str());
        return kE_PATH_NOT_FOUND;
    }
    const std::vector<u8> payload = shelllink_serialize(m, st, save_path);
    auto h = m_vfs->open(save_path,
                         capsule::AccessMode::Write,
                         capsule::ShareMode::Read,
                         capsule::CreationDisposition::CreateAlways);
    if (h.is_err()) {
        VITREO_TRACE("[ole32] IPersistFile::Save open failed: %s\n", save_path.c_str());
        return vfs_error_hresult(h.error());
    }
    const auto write_result = m_vfs->write(h.value(), payload);
    const auto close_result = m_vfs->close(h.value());
    if (write_result.is_err() || write_result.value() != payload.size() ||
        close_result.is_err()) {
        ipc::ipc_log("ShellLink IPersistFile::Save failed write_ok=%d",
                     write_result.is_ok() ? 1 : 0);
        return 0x80030070u;  // STG_E_MEDIUMFULL: the bytes did not all reach the file
    }
    if (remember) {
        // Learn IPersistFile::Save: fRemember makes the file current and
        // clears the dirty flag (measured: IsDirty S_FALSE after Save).
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_shell_links.find(sid);
        if (it != m_shell_links.end()) {
            it->second.cur_file = save_path;
            it->second.dirty = false;
        }
    }
    VITREO_TRACE("[ole32] IPersistFile::Save wrote shortcut: %s -> target=%s\n",
                 save_path.c_str(), st.target_path.c_str());
    return com::S_OK;
}

u32 ComCoreManager::shelllink_persist_load(Marshaler& m) {
    // HRESULT Load(LPCOLESTR pszFileName, DWORD dwMode). The mode only says
    // how the file may be opened; the link is read either way.
    u32 sid = 0;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
        if (it == m_iface_to_shelllink.end()) return com::E_INVALIDARG;
        sid = it->second.shell_link_id;
    }
    auto path_r = m.read_wide_string(m.arg_ptr(1));
    if (m.arg_ptr(1) == 0 || path_r.is_err() || path_r.value().empty()) return com::E_INVALIDARG;
    if (m_vfs == nullptr) return E_FAIL;
    const std::string path = path_r.value();
    // Measured: a missing file is HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND), a
    // directory E_ACCESSDENIED.
    auto info = m_vfs->stat(path);
    if (info.is_err()) return vfs_error_hresult(info.error());
    if ((static_cast<u32>(info.value().attributes) & 0x10u) != 0) return kE_ACCESSDENIED;
    auto h = m_vfs->open(path, capsule::AccessMode::Read, capsule::ShareMode::Read,
                         capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) return vfs_error_hresult(h.error());
    std::vector<u8> bytes;
    std::vector<u8> chunk(65536);
    for (;;) {
        auto n = m_vfs->read(h.value(), chunk);
        if (n.is_err() || n.value() == 0) break;
        bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
    }
    (void)m_vfs->close(h.value());
    usize at = 0;
    const shell_link::Reader reader = [&](u8* out, usize size) {
        const usize n = std::min(size, bytes.size() - at);
        if (n != 0) std::memcpy(out, bytes.data() + at, n);
        at += n;
        return n;
    };
    shell_link::LinkData loaded;
    std::string unresolved;
    const u32 hr = shell_link::read_link(reader, loaded, unresolved);
    if (!unresolved.empty()) report_once("IPersistFile::Load: " + unresolved);
    // Measured: the object is reset even when Load fails.
    shelllink_apply_loaded(m, sid, loaded);
    if ((hr & 0x80000000u) == 0) {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_shell_links.find(sid);
        if (it != m_shell_links.end()) it->second.cur_file = path;
    }
    ipc::ipc_log("ShellLink IPersistFile::Load '%s' -> 0x%08x target='%s'", path.c_str(), hr,
                 loaded.target.c_str());
    return hr;
}

u32 ComCoreManager::shelllink_persist_is_dirty(Marshaler& m) {
    VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
    (void)binding;
    // Measured: S_FALSE for a new link and after Load / Save, S_OK after a
    // setter.
    return st.dirty ? com::S_OK : com::S_FALSE;
}

u32 ComCoreManager::shelllink_persist_get_class_id(Marshaler& m) {
    GuestAddr pclsid = m.arg_ptr(1);
    if (pclsid == 0) return com::E_INVALIDARG;
    auto wr = m.write_struct<Guid>(pclsid, CLSID_SHELLLINK);
    return wr.is_ok() ? com::S_OK : com::E_INVALIDARG;
}

u32 ComCoreManager::shelllink_persist_save_completed(Marshaler& m) {
    auto path = m.read_wide_string(m.arg_ptr(1));
    ipc::ipc_log("ShellLink IPersistFile::SaveCompleted '%s'",
                 path.is_ok() ? path.value().c_str() : "(null)");
    return com::S_OK;
}

u32 ComCoreManager::shelllink_persist_get_cur_file(Marshaler& m) {
    // HRESULT GetCurFile(LPOLESTR* ppszFileName). Measured: S_FALSE with NULL
    // before any Load or remembered Save; afterwards S_OK and a task-memory
    // copy of the file name.
    std::string cur;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(st, binding);
        (void)binding;
        cur = st.cur_file;
    }
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_INVALIDARG;
    if (cur.empty()) {
        (void)m.write_ptr(out, 0);
        return com::S_FALSE;
    }
    const std::vector<u16> wide = utf8_to_utf16(cur);
    const GuestAddr text = co_task_mem_alloc_guest((wide.size() + 1) * 2);
    if (text == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY;
    }
    for (usize i = 0; i <= wide.size(); ++i) (void)m.write_u16(text + i * 2, i < wide.size() ? wide[i] : 0);
    (void)m.write_ptr(out, text);
    return com::S_OK;
}

u32 ComCoreManager::shelllink_stream_load(Marshaler& m) {
    // HRESULT IPersistStream::Load(IStream* pStm): the link is read through
    // ISequentialStream::Read (slot 3) and the stream is left just after the
    // TerminalBlock (measured: 1,881 of 1,881 bytes consumed, trailing data
    // untouched).
    u32 sid = 0;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
        if (it == m_iface_to_shelllink.end()) return com::E_INVALIDARG;
        sid = it->second.shell_link_id;
    }
    const GuestAddr stream = m.arg_ptr(1);
    if (stream == 0) return com::E_INVALIDARG;
    constexpr usize kChunk = 4096;
    const GuestAddr buffer = co_task_mem_alloc_guest(kChunk + 8);
    if (buffer == 0) return E_OUTOFMEMORY;
    const shell_link::Reader reader = [&](u8* out, usize size) {
        usize done = 0;
        while (done < size) {
            const usize want = std::min(kChunk, size - done);
            (void)m.write_u32(buffer + kChunk, 0);
            const u64 args[4] = {stream, buffer, want, buffer + kChunk};
            const u32 hr = guest_vtable_call(m, stream, 3, args, 4);
            const u32 got = std::min<u32>(m.read_u32(buffer + kChunk).value_or(0),
                                          static_cast<u32>(want));
            if ((hr & 0x80000000u) != 0 || got == 0) break;
            if (m.memory().read_bytes(buffer, out + done, got).is_err()) break;
            done += got;
            if (got < want) break;
        }
        return done;
    };
    shell_link::LinkData loaded;
    std::string unresolved;
    const u32 hr = shell_link::read_link(reader, loaded, unresolved);
    co_task_mem_free_guest(buffer);
    if (!unresolved.empty()) report_once("IPersistStream::Load: " + unresolved);
    shelllink_apply_loaded(m, sid, loaded);
    return hr;
}

u32 ComCoreManager::shelllink_stream_save(Marshaler& m) {
    // HRESULT IPersistStream::Save(IStream* pStm, BOOL fClearDirty): the same
    // bytes IPersistFile::Save writes (measured), through
    // ISequentialStream::Write (slot 4).
    ShellLinkState st;
    u32 sid = 0;
    {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_iface_to_shelllink.find(m.arg_ptr(0));
        if (it == m_iface_to_shelllink.end()) return com::E_INVALIDARG;
        sid = it->second.shell_link_id;
        auto state = m_shell_links.find(sid);
        if (state == m_shell_links.end()) return com::E_INVALIDARG;
        st = state->second;
    }
    const GuestAddr stream = m.arg_ptr(1);
    const bool clear_dirty = static_cast<u32>(m.arg(2)) != 0;
    if (stream == 0) return com::E_INVALIDARG;
    const std::vector<u8> payload = shelllink_serialize(m, st, st.cur_file);
    const GuestAddr buffer = co_task_mem_alloc_guest(payload.size() + 8);
    if (buffer == 0) return E_OUTOFMEMORY;
    (void)m.memory().write_bytes(buffer, payload.data(), payload.size());
    (void)m.write_u32(buffer + payload.size(), 0);
    const u64 args[4] = {stream, buffer, payload.size(), buffer + payload.size()};
    const u32 hr = guest_vtable_call(m, stream, 4, args, 4);
    const u32 written = m.read_u32(buffer + payload.size()).value_or(0);
    co_task_mem_free_guest(buffer);
    if ((hr & 0x80000000u) != 0) return hr;
    if (written != payload.size()) return 0x80030070u;  // STG_E_MEDIUMFULL
    if (clear_dirty) {
        std::lock_guard lock(m_shell_links_mutex);
        auto it = m_shell_links.find(sid);
        if (it != m_shell_links.end()) it->second.dirty = false;
    }
    return com::S_OK;
}

u32 ComCoreManager::shelllink_stream_get_size_max(Marshaler& m) {
    ShellLinkState st;
    {
        VITREO_SHELLLINK_STATE_OR_RETURN(state, binding);
        (void)binding;
        st = state;
    }
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_INVALIDARG;
    // Measured: 16384, more than the link needs; a link that serializes
    // larger reports its own size, which is the maximum Save writes.
    const u64 size = std::max<u64>(kStreamSizeMax, shelllink_serialize(m, st, st.cur_file).size());
    return m.write_u64(out, size).is_ok() ? com::S_OK : com::E_INVALIDARG;
}

#undef VITREO_SHELLLINK_STATE_OR_RETURN

// =============================================================================
// IPropertyStore (propsys.h) on CLSID_ShellLink. Measured
// (shelllink_propstore_probe): SetValue accepts every PROPVARIANT type and
// stores a copy (a later SetValue replaces type and value); VT_EMPTY keeps the
// key in GetCount but nothing is saved for it; GetValue of an unset key is
// S_OK with VT_EMPTY; GetAt out of range zeroes the key and returns
// E_INVALIDARG; Commit is S_OK and is not needed before IPersistFile::Save.
// =============================================================================

namespace {

constexpr u32 kPropertyKeySize = 20;  // GUID fmtid + DWORD pid

struct PropertyKey {
    Guid fmtid{};
    u32 pid{0};
};

[[nodiscard]] bool read_property_key(Marshaler& m, GuestAddr at, PropertyKey& key) {
    if (at == 0) return false;
    auto g = m.read_struct<Guid>(at);
    auto p = m.read_u32(at + 16);
    if (g.is_err() || p.is_err()) return false;
    key.fmtid = g.value();
    key.pid = p.value();
    return true;
}

}  // namespace

#define VITREO_SHELLLINK_PROPS_OR_RETURN(props_var)                               \
    std::lock_guard lock(m_shell_links_mutex);                                    \
    auto bind_it = m_iface_to_shelllink.find(m.arg_ptr(0));                       \
    if (bind_it == m_iface_to_shelllink.end()) return com::E_INVALIDARG;          \
    auto link_it = m_shell_links.find(bind_it->second.shell_link_id);             \
    if (link_it == m_shell_links.end()) return com::E_INVALIDARG;                 \
    auto& props_var = link_it->second.properties

u32 ComCoreManager::shelllink_propstore_get_count(Marshaler& m) {
    VITREO_SHELLLINK_PROPS_OR_RETURN(props);
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0) return com::E_POINTER;
    return m.write_u32(out, static_cast<u32>(props.size())).is_ok() ? com::S_OK
                                                                      : com::E_POINTER;
}

u32 ComCoreManager::shelllink_propstore_get_at(Marshaler& m) {
    VITREO_SHELLLINK_PROPS_OR_RETURN(props);
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    if (out == 0) return com::E_POINTER;
    if (index >= props.size()) {
        const std::vector<u8> zeros(kPropertyKeySize, 0);
        (void)m.memory().write_bytes(out, zeros.data(), zeros.size());
        return com::E_INVALIDARG;
    }
    (void)m.write_struct<Guid>(out, props[index].fmtid);
    (void)m.write_u32(out + 16, props[index].pid);
    return com::S_OK;
}

u32 ComCoreManager::shelllink_propstore_get_value(Marshaler& m) {
    PropertyKey key;
    const GuestAddr out = m.arg_ptr(2);
    if (!read_property_key(m, m.arg_ptr(1), key) || out == 0) return com::E_POINTER;
    GuestAddr stored = 0;
    {
        VITREO_SHELLLINK_PROPS_OR_RETURN(props);
        for (const auto& prop : props) {
            if (guid_equal(prop.fmtid, key.fmtid) && prop.pid == key.pid) {
                stored = prop.value;
                break;
            }
        }
    }
    if (stored == 0) {
        // PropVariantInit: VT_EMPTY, S_OK.
        const std::vector<u8> zeros(m.cpu_is_64bit() ? 24u : 16u, 0);
        (void)m.memory().write_bytes(out, zeros.data(), zeros.size());
        return com::S_OK;
    }
    return prop_variant_copy_at(m, out, stored);
}

u32 ComCoreManager::shelllink_propstore_set_value(Marshaler& m) {
    PropertyKey key;
    const GuestAddr src = m.arg_ptr(2);
    if (!read_property_key(m, m.arg_ptr(1), key) || src == 0) return com::E_POINTER;
    const u32 pv_size = m.cpu_is_64bit() ? 24u : 16u;
    const GuestAddr copy = co_task_mem_alloc_guest(pv_size);
    if (copy == 0) return E_OUTOFMEMORY;
    const u32 hr = prop_variant_copy_at(m, copy, src);
    if ((hr & 0x80000000u) != 0) {
        co_task_mem_free_guest(copy);
        return hr;
    }
    GuestAddr previous = 0;
    {
        VITREO_SHELLLINK_PROPS_OR_RETURN(props);
        bool replaced = false;
        for (auto& prop : props) {
            if (guid_equal(prop.fmtid, key.fmtid) && prop.pid == key.pid) {
                previous = prop.value;
                prop.value = copy;
                replaced = true;
                break;
            }
        }
        if (!replaced) props.push_back({key.fmtid, key.pid, copy});
        link_it->second.dirty = true;
    }
    if (previous != 0) {
        (void)prop_variant_clear_at(m, previous);
        co_task_mem_free_guest(previous);
    }
    return com::S_OK;
}

u32 ComCoreManager::shelllink_propstore_commit(Marshaler& m) {
    VITREO_SHELLLINK_PROPS_OR_RETURN(props);
    (void)props;
    return com::S_OK;
}

#undef VITREO_SHELLLINK_PROPS_OR_RETURN

// [MS-SHLLINK] 2.5.7 PropertyStoreDataBlock: BlockSize, 0xA0000009, then
// [MS-PROPSTORE] serialized storages (one per FMTID: StorageSize, "1SPS",
// FMTID, integer-named values, 0) and a 0 terminator. Each value is
// ValueSize, Id, Reserved(0), then a TypedPropertyValue (type, 2 pad bytes,
// data padded to 4). Data layouts per type are the Windows bytes in
// shelllink_propstore_probe*.expected. VT_EMPTY values are omitted.
std::vector<u8> ComCoreManager::shelllink_property_block(
    Marshaler& m, const std::vector<ShellLinkState::Property>& props) {
    // Windows also writes the creating user's SID ({46588AE2-...},4) and the
    // target's volume GUID ({446D16B1-...},104); Vitreo has no volume GUIDs
    // and writes neither (contracts/ole32 note).
    auto put_u16 = [](std::vector<u8>& out, u16 v) {
        out.push_back(static_cast<u8>(v));
        out.push_back(static_cast<u8>(v >> 8));
    };
    auto put_u32 = [](std::vector<u8>& out, u32 v) {
        for (u32 shift = 0; shift < 32; shift += 8) out.push_back(static_cast<u8>(v >> shift));
    };
    auto pad4 = [](std::vector<u8>& out) {
        while (out.size() % 4 != 0) out.push_back(0);
    };
    auto put_utf16 = [&](std::vector<u8>& out, const std::vector<u16>& chars) {
        for (const u16 c : chars) put_u16(out, c);
    };
    auto read_wide = [&](GuestAddr at) {
        std::vector<u16> chars;
        for (u32 i = 0; at != 0 && i < 0x100000; ++i) {
            const u16 c = m.read_u16(at + i * 2).value_or(0);
            if (c == 0) break;
            chars.push_back(c);
        }
        chars.push_back(0);
        return chars;
    };
    static const Guid kStringNamedFmtid{
        0xD5CDD505u, 0x2E9Cu, 0x101Bu, {0x93, 0x97, 0x08, 0x00, 0x2B, 0x2C, 0xF9, 0xAE}};
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;

    // Typed value (type + pad + data), or nullopt when not serializable here.
    auto typed_value = [&](GuestAddr pv, std::vector<u8>& out) -> bool {
        const u16 vt = m.read_u16(pv).value_or(0);
        const GuestAddr value = pv + 8;
        put_u16(out, vt);
        put_u16(out, 0);
        switch (vt) {
        case 1:  // VT_NULL
            return true;
        case 16: case 17:  // VT_I1, VT_UI1
            out.push_back(m.read_u8(value).value_or(0));
            pad4(out);
            return true;
        case 2: case 18: case 11:  // VT_I2, VT_UI2, VT_BOOL
            put_u16(out, m.read_u16(value).value_or(0));
            pad4(out);
            return true;
        case 3: case 19: case 22: case 23: case 4: case 10:  // I4 UI4 INT UINT R4 ERROR
            put_u32(out, m.read_u32(value).value_or(0));
            return true;
        case 20: case 21: case 5: case 6: case 7: case 64:  // I8 UI8 R8 CY DATE FILETIME
            put_u32(out, m.read_u32(value).value_or(0));
            put_u32(out, m.read_u32(value + 4).value_or(0));
            return true;
        case 72: {  // VT_CLSID: puuid -> 16 bytes
            const GuestAddr guid = static_cast<GuestAddr>(m.read_ptr(value).value_or(0));
            for (u32 i = 0; i < 16; ++i) out.push_back(guid ? m.read_u8(guid + i).value_or(0) : 0);
            return true;
        }
        case 31: {  // VT_LPWSTR: character count incl. NUL, UTF-16
            const auto chars = read_wide(static_cast<GuestAddr>(m.read_ptr(value).value_or(0)));
            put_u32(out, static_cast<u32>(chars.size()));
            put_utf16(out, chars);
            pad4(out);
            return true;
        }
        case 8: {  // VT_BSTR: byte count incl. NUL, UTF-16
            const GuestAddr bstr = static_cast<GuestAddr>(m.read_ptr(value).value_or(0));
            const u32 bytes = bstr ? m.read_u32(bstr - 4).value_or(0) : 0;
            put_u32(out, bstr ? bytes + 2 : 0);
            for (u32 i = 0; i < bytes; ++i) out.push_back(m.read_u8(bstr + i).value_or(0));
            if (bstr) put_u16(out, 0);
            pad4(out);
            return true;
        }
        case 30: {  // VT_LPSTR: widened to UTF-16, byte count incl. NUL
            const GuestAddr str = static_cast<GuestAddr>(m.read_ptr(value).value_or(0));
            std::string narrow;
            for (u32 i = 0; str != 0 && i < 0x100000; ++i) {
                const u8 c = m.read_u8(str + i).value_or(0);
                if (c == 0) break;
                narrow.push_back(static_cast<char>(c));
            }
            std::vector<u16> chars(narrow.size() * 2 + 4, 0);
            const auto r = codepage::multi_byte_to_wide(
                codepage::kCpAcp, 0, reinterpret_cast<const u8*>(narrow.data()),
                narrow.size(), chars.data(), chars.size());
            chars.resize(r.count);
            chars.push_back(0);
            put_u32(out, static_cast<u32>(chars.size() * 2));
            put_utf16(out, chars);
            pad4(out);
            return true;
        }
        default:
            (void)ptr;
            return false;
        }
    };

    std::vector<Guid> order;
    for (const auto& prop : props) {
        if (std::none_of(order.begin(), order.end(),
                         [&](const Guid& g) { return guid_equal(g, prop.fmtid); })) {
            order.push_back(prop.fmtid);
        }
    }
    std::vector<u8> storages;
    for (const Guid& fmtid : order) {
        if (guid_equal(fmtid, kStringNamedFmtid)) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!ShellLink IPersistFile::Save: string-named property storage (FMTID_SummaryInformation-style names) is not written\n");
            });
            continue;
        }
        std::vector<u8> values;
        for (const auto& prop : props) {
            if (!guid_equal(prop.fmtid, fmtid)) continue;
            const u16 vt = m.read_u16(prop.value).value_or(0);
            if (vt == 0) continue;  // VT_EMPTY is not saved
            std::vector<u8> typed;
            if (!typed_value(prop.value, typed)) {
                static std::once_flag once;
                std::call_once(once, [vt] {
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED ole32!ShellLink IPersistFile::Save: serializing PROPVARIANT vt=0x%x (value not written)\n", vt);
                });
                continue;
            }
            put_u32(values, static_cast<u32>(4 + 4 + 1 + typed.size()));
            put_u32(values, prop.pid);
            values.push_back(0);
            values.insert(values.end(), typed.begin(), typed.end());
        }
        std::vector<u8> storage;
        put_u32(storage, static_cast<u32>(4 + 4 + 16 + values.size() + 4));
        put_u32(storage, 0x53505331u);  // "1SPS"
        const auto* g = reinterpret_cast<const u8*>(&fmtid);
        storage.insert(storage.end(), g, g + sizeof(Guid));
        storage.insert(storage.end(), values.begin(), values.end());
        put_u32(storage, 0);
        storages.insert(storages.end(), storage.begin(), storage.end());
    }
    if (storages.empty()) return {};
    std::vector<u8> block;
    put_u32(block, static_cast<u32>(4 + 4 + storages.size() + 4));
    put_u32(block, 0xA0000009u);
    block.insert(block.end(), storages.begin(), storages.end());
    put_u32(block, 0);
    return block;
}

// The inverse of shelllink_property_block for a loaded link: each integer-
// named value of each serialized storage ([MS-PROPSTORE] 2.2/2.3) becomes a
// guest PROPVARIANT the link owns, in the layouts the writer above produces.
std::vector<ComCoreManager::ShellLinkState::Property> ComCoreManager::shelllink_load_properties(
    Marshaler& m, const std::vector<u8>& storages) {
    std::vector<ShellLinkState::Property> out;
    static const Guid kStringNamedFmtid{
        0xD5CDD505u, 0x2E9Cu, 0x101Bu, {0x93, 0x97, 0x08, 0x00, 0x2B, 0x2C, 0xF9, 0xAE}};
    const auto rd16 = [&](usize at) -> u16 {
        return at + 2 <= storages.size() ? static_cast<u16>(storages[at] | (storages[at + 1] << 8)) : 0;
    };
    const auto rd32 = [&](usize at) -> u32 {
        return at + 4 <= storages.size()
            ? static_cast<u32>(storages[at]) | (static_cast<u32>(storages[at + 1]) << 8) |
              (static_cast<u32>(storages[at + 2]) << 16) | (static_cast<u32>(storages[at + 3]) << 24)
            : 0;
    };
    const u32 pv_size = m.cpu_is_64bit() ? 24u : 16u;
    const auto task_copy = [&](const u8* data, usize n) -> GuestAddr {
        const GuestAddr p = co_task_mem_alloc_guest(n == 0 ? 1 : n);
        if (p != 0 && n != 0) (void)m.memory().write_bytes(p, data, n);
        return p;
    };
    usize at = 0;
    while (at + 4 <= storages.size()) {
        const u32 storage_size = rd32(at);
        if (storage_size == 0) break;  // terminating storage
        if (storage_size < 24 || at + storage_size > storages.size() || rd32(at + 4) != 0x53505331u) break;
        Guid fmtid{};
        std::memcpy(&fmtid, storages.data() + at + 8, sizeof(Guid));
        const usize end = at + storage_size;
        if (guid_equal(fmtid, kStringNamedFmtid)) {
            report_once("IPersistFile::Load: string-named property storage is not read");
            at = end;
            continue;
        }
        usize v = at + 24;
        while (v + 4 <= end) {
            const u32 value_size = rd32(v);
            if (value_size == 0 || v + value_size > end || value_size < 13) break;
            const u32 pid = rd32(v + 4);
            const usize data = v + 13;  // after ValueSize, Id, Reserved, type, padding
            const u16 vt = rd16(v + 9);
            const GuestAddr pv = co_task_mem_alloc_guest(pv_size);
            if (pv == 0) break;
            const std::vector<u8> zeros(pv_size, 0);
            (void)m.memory().write_bytes(pv, zeros.data(), zeros.size());
            bool ok = true;
            switch (vt) {
            case 1: break;  // VT_NULL
            case 16: case 17: (void)m.write_u8(pv + 8, storages[data]); break;
            case 2: case 18: case 11: (void)m.write_u16(pv + 8, rd16(data)); break;
            case 3: case 19: case 22: case 23: case 4: case 10: (void)m.write_u32(pv + 8, rd32(data)); break;
            case 20: case 21: case 5: case 6: case 7: case 64:
                (void)m.write_u32(pv + 8, rd32(data));
                (void)m.write_u32(pv + 12, rd32(data + 4));
                break;
            case 72: {  // VT_CLSID
                const GuestAddr g = data + 16 <= end ? task_copy(storages.data() + data, 16) : 0;
                ok = g != 0;
                (void)m.write_ptr(pv + 8, g);
                break;
            }
            case 31: {  // VT_LPWSTR: character count incl. NUL, UTF-16
                const usize chars = rd32(data);
                ok = data + 4 + chars * 2 <= end;
                if (ok) (void)m.write_ptr(pv + 8, task_copy(storages.data() + data + 4, chars * 2));
                break;
            }
            case 8: {  // VT_BSTR: byte count incl. NUL
                const usize bytes = rd32(data);
                ok = bytes >= 2 && data + 4 + bytes <= end;
                if (ok) {
                    const GuestAddr tmp = task_copy(storages.data() + data + 4, bytes);
                    const GuestAddr bstr = static_cast<GuestAddr>(
                        call_oleaut32(m, "SysAllocStringLen", {tmp, (bytes - 2) / 2}));
                    co_task_mem_free_guest(tmp);
                    ok = bstr != 0 && bstr != 0x8007000Eu;
                    if (ok) (void)m.write_ptr(pv + 8, bstr);
                }
                break;
            }
            case 30: {  // VT_LPSTR: written widened to UTF-16 (byte count incl. NUL)
                const usize bytes = rd32(data);
                ok = bytes >= 2 && data + 4 + bytes <= end;
                if (ok) {
                    std::vector<u16> wide((bytes - 2) / 2);
                    for (usize i = 0; i < wide.size(); ++i) wide[i] = rd16(data + 4 + 2 * i);
                    std::vector<u8> narrow(wide.size() * 4 + 4);
                    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, wide.data(), wide.size(),
                                                                narrow.data(), narrow.size(), nullptr, false);
                    narrow.resize(r.count);
                    narrow.push_back(0);
                    (void)m.write_ptr(pv + 8, task_copy(narrow.data(), narrow.size()));
                }
                break;
            }
            default:
                report_once("IPersistFile::Load: PROPVARIANT type " + std::to_string(vt) +
                            " in the PropertyStoreDataBlock is not read");
                ok = false;
                break;
            }
            if (ok) {
                (void)m.write_u16(pv, vt);
                out.push_back({fmtid, pid, pv});
            } else {
                co_task_mem_free_guest(pv);
            }
            v += value_size;
        }
        at = end;
    }
    return out;
}

} // namespace vitreo::winapi::ole32
