/// @file shell_file_icons.cpp
/// @brief The shell's system image lists and SHGetFileInfo's icon flags
/// (SHGFI_ICON, SHGFI_SYSICONINDEX, SHGFI_ICONLOCATION).
///
/// Learn SHGetFileInfoW: SHGFI_SYSICONINDEX returns the system image list
/// (small with SHGFI_SMALLICON, else large) and the icon's index in it;
/// SHGFI_ICON hands back an HICON the caller destroys; SHGFI_ICONLOCATION
/// names the file holding the icon and its index. Measured on Windows 11
/// (tools/oracle_probe/comctl_bars_probe, identical x86/x64):
///  - the small list is 16x16, the large 32x32, and they are different lists
///    whose indices agree; ImageList_Destroy on one answers TRUE and keeps it;
///  - SHGFI_ICON alone returns 1 and also fills iIcon;
///  - a missing path fails with ERROR_PATH_NOT_FOUND / FILE_NOT_FOUND and
///    leaves iIcon alone; a NULL psfi returns 0 with the last error untouched.
///
/// Where an icon comes from follows the shell: an .exe/.ico shows its own
/// first icon, a registered type its DefaultIcon / program icon
/// (association_icon_location), anything else the host's (Finder's) icon for
/// that kind of item. No Windows-derived icon art is carried.

#include "winapi/system/shell32/shell_paths.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "winapi/com/ole32/shell_link_format.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <mutex>

namespace vitreo::winapi::inline shell32 {

namespace {
constexpr u32 SHGFI_ICON = 0x100, SHGFI_ICONLOCATION = 0x1000, SHGFI_SYSICONINDEX = 0x4000,
              SHGFI_LINKOVERLAY = 0x8000, SHGFI_SELECTED = 0x10000, SHGFI_SMALLICON = 0x1,
              SHGFI_OPENICON = 0x2, SHGFI_SHELLICONSIZE = 0x4, SHGFI_ADDOVERLAYS = 0x20,
              SHGFI_OVERLAYINDEX = 0x40;
/// IDO_SHGIOI_LINK's overlay (shgfi_overlay_probe SHGetIconOverlayIndexW LINK=2).
constexpr i32 kLinkOverlay = 2;
/// plain_icon_index's pseudo path for an explicit "<file>,<index>" icon
/// location (a shortcut's IconLocation / IconFile); ",0" alone is the
/// unknown-file icon. '|' cannot appear in a Win32 path.
constexpr std::string_view kIconSourcePrefix = "|icon|";

void note_once(const char* what) {
    static std::mutex mutex;
    static std::vector<std::string> seen;
    std::lock_guard lock(mutex);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!SHGetFileInfoW: %s\n", what);
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
} // namespace

u32 ShellPathManager::system_image_list(bool small) {
    if (m_comctl32_manager == nullptr) return 0;
    std::lock_guard lock(m_system_icon_mutex);
    auto& store = m_comctl32_manager->image_lists();
    constexpr u32 flags = 0x21;  // ILC_COLOR32 | ILC_MASK
    if (m_system_image_list == 0 || !store.exists(m_system_image_list)) {
        m_system_image_list = store.create(16, 16, flags, 64, 64);
        store.mark_system(m_system_image_list);
    }
    if (m_system_image_list_large == 0 || !store.exists(m_system_image_list_large)) {
        m_system_image_list_large = store.create(32, 32, flags, 64, 64);
        store.mark_system(m_system_image_list_large);
    }
    // The link overlay (SHGetIconOverlayIndex IDO_SHGIOI_LINK = 2,
    // shgfi_overlay_probe: overlay slot 2 drawn bottom-left) in both lists
    // at the same index: the host's alias badge, never Windows art.
    if (store.overlay_image(m_system_image_list, kLinkOverlay) < 0 ||
        store.overlay_image(m_system_image_list_large, kLinkOverlay) < 0) {
        std::vector<u8> b16, b32;
        using Kind = windowing::CocoaBridge::HostIconKind;
        if (m_bridge.host_icon_rgba(Kind::AliasBadge, "", 16, b16) &&
            m_bridge.host_icon_rgba(Kind::AliasBadge, "", 32, b32)) {
            std::vector<u8> m16(16 * 16), m32(32 * 32);
            for (usize i = 0; i < m16.size(); ++i) m16[i] = b16[i * 4 + 3] == 0;
            for (usize i = 0; i < m32.size(); ++i) m32[i] = b32[i * 4 + 3] == 0;
            const i32 si = store.add_strip(m_system_image_list, 16, 16, b16, m16, true);
            const i32 li = store.add_strip(m_system_image_list_large, 32, 32, b32, m32, true);
            if (si >= 0 && si == li) {
                (void)store.set_overlay(m_system_image_list, si, kLinkOverlay);
                (void)store.set_overlay(m_system_image_list_large, li, kLinkOverlay);
            }
        }
    }
    return small ? m_system_image_list : m_system_image_list_large;
}

i32 ShellPathManager::plain_icon_index(const std::string& path, bool directory, bool open,
                                       std::string* location_file, i32* location_index) {
    if (m_comctl32_manager == nullptr) return -1;
    const u32 small = system_image_list(true);
    const u32 large = system_image_list(false);
    if (small == 0 || large == 0) return -1;

    // The icon source, as the shell picks it.
    using Kind = windowing::CocoaBridge::HostIconKind;
    std::string leaf = path;
    while (leaf.size() > 3 && (leaf.back() == '\\' || leaf.back() == '/')) leaf.pop_back();
    const bool drive_root = directory && leaf.size() <= 3 && leaf.size() >= 2 && leaf[1] == ':';
    if (const auto slash = leaf.find_last_of("\\/"); slash != std::string::npos) leaf = leaf.substr(slash + 1);
    const auto dot = leaf.rfind('.');
    const std::string ext = (!directory && dot != std::string::npos) ? lower(leaf.substr(dot + 1)) : "";

    std::string key;
    Kind host_kind = Kind::Document;
    std::string icon_file;
    i32 icon_index = 0;
    if (path.rfind(kIconSourcePrefix, 0) == 0) {
        // A shortcut's own icon location: "<file>,<index>" after the prefix.
        const std::string spec = path.substr(kIconSourcePrefix.size());
        const usize comma = spec.find_last_of(',');
        icon_file = spec.substr(0, comma);
        icon_index = static_cast<i32>(std::strtol(spec.c_str() + comma + 1, nullptr, 10));
        key = "loc:" + lower(icon_file) + "," + std::to_string(icon_index);
        host_kind = Kind::Document;
        if (icon_file.empty()) key = "host:document";  // the unknown-file icon
    }
    else if (drive_root) { key = "host:drive"; host_kind = Kind::Drive; }
    else if (directory) { key = open ? "host:openfolder" : "host:folder"; host_kind = open ? Kind::OpenFolder : Kind::Folder; }
    else if (ext == "exe" || ext == "ico") { key = "file:" + lower(path); icon_file = path; }
    else if (auto location = association_icon_location(path)) {
        icon_file = location->first;
        icon_index = location->second;
        key = "loc:" + lower(icon_file) + "," + std::to_string(icon_index);
    } else { key = "ext:" + ext; host_kind = Kind::Extension; }

    {
        std::lock_guard lock(m_system_icon_mutex);
        if (auto it = m_system_icon_index.find(key); it != m_system_icon_index.end()) {
            if (auto loc = m_system_icon_location.find(key); loc != m_system_icon_location.end()) {
                if (location_file) *location_file = loc->second.first;
                if (location_index) *location_index = loc->second.second;
            }
            return it->second;
        }
    }

    auto& store = m_comctl32_manager->image_lists();
    i32 index = -1;
    if (!icon_file.empty()) {
        const u64 hicon = extract_icon(icon_file, true, static_cast<u32>(icon_index));
        if (hicon > 1) {
            index = m_comctl32_manager->image_list_replace_icon(small, -1, static_cast<u32>(hicon));
            const i32 large_index = m_comctl32_manager->image_list_replace_icon(large, -1, static_cast<u32>(hicon));
            if (m_icon_resources) (void)m_icon_resources->destroy_icon_object(static_cast<u32>(hicon));
            if (index != large_index) index = -1;
        }
        if (index < 0) {
            // No icon resource: the generic program / document icon.
            icon_file.clear();
            icon_index = 0;
            if (path.rfind(kIconSourcePrefix, 0) == 0) {
                // An icon location that yields no icon: the unknown-file
                // icon (shgfi_link_icon_probe u4_envicon.url: image 0).
                host_kind = Kind::Document;
                key = "host:document";
            } else {
                host_kind = ext == "exe" ? Kind::Executable : Kind::Extension;
                key = ext == "exe" ? "host:exe" : "ext:" + ext;
            }
            std::lock_guard lock(m_system_icon_mutex);
            if (auto it = m_system_icon_index.find(key); it != m_system_icon_index.end()) return it->second;
        }
    }
    if (index < 0) {
        std::vector<u8> s16, s32;
        if (!m_bridge.host_icon_rgba(host_kind, ext, 16, s16) || !m_bridge.host_icon_rgba(host_kind, ext, 32, s32))
            return -1;
        std::vector<u8> mask16(16 * 16), mask32(32 * 32);
        for (usize i = 0; i < mask16.size(); ++i) mask16[i] = s16[i * 4 + 3] == 0;
        for (usize i = 0; i < mask32.size(); ++i) mask32[i] = s32[i * 4 + 3] == 0;
        index = store.add_strip(small, 16, 16, s16, mask16, true);
        const i32 large_index = store.add_strip(large, 32, 32, s32, mask32, true);
        if (index != large_index) return -1;
    }
    {
        std::lock_guard lock(m_system_icon_mutex);
        m_system_icon_index[key] = index;
        m_system_icon_location[key] = {icon_file, icon_index};
    }
    if (location_file) *location_file = icon_file;
    if (location_index) *location_index = icon_index;
    return index;
}

namespace {

// HKCR lnkfile / InternetShortcut shellex\IconHandler (reg query on winoracle).
constexpr std::string_view kClsidShellLink = "{00021401-0000-0000-c000-000000000046}";
constexpr std::string_view kClsidInternetShortcut = "{fbf23b40-e3f0-101b-8488-00aa003e56f8}";

/// Whole file through the VFS; nullopt when it cannot be read.
std::optional<std::vector<u8>> read_whole(capsule::Vfs& vfs, const std::string& path) {
    auto h = vfs.open(path, capsule::AccessMode::Read, capsule::ShareMode::Read,
                      capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) return std::nullopt;
    std::vector<u8> bytes;
    std::vector<u8> chunk(65536);
    for (;;) {
        auto n = vfs.read(h.value(), chunk);
        if (n.is_err() || n.value() == 0) break;
        bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n.value()));
        if (bytes.size() > (1u << 20)) break;  // shortcuts are small
    }
    (void)vfs.close(h.value());
    return bytes;
}

/// The [InternetShortcut] section's values (Learn "Internet Shortcuts":
/// URL, IconFile, IconIndex), names compared without case.
struct UrlShortcut {
    std::string url, icon_file;
    std::optional<i32> icon_index;
};
UrlShortcut parse_url_shortcut(const std::vector<u8>& bytes) {
    UrlShortcut out;
    std::string text(bytes.begin(), bytes.end());
    bool in_section = false;
    usize at = 0;
    while (at < text.size()) {
        usize end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line.front() == '[') {
            in_section = lower(line) == "[internetshortcut]";
            continue;
        }
        if (!in_section) continue;
        const usize eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string name = lower(line.substr(0, eq));
        const std::string value = line.substr(eq + 1);
        if (name == "url") out.url = value;
        else if (name == "iconfile") out.icon_file = value;
        else if (name == "iconindex") {
            char* stop = nullptr;
            const long parsed = std::strtol(value.c_str(), &stop, 10);
            if (stop != value.c_str()) out.icon_index = static_cast<i32>(parsed);
        }
    }
    return out;
}

} // namespace

i32 ShellPathManager::system_icon_index(const std::string& path, bool directory, bool open,
                                        std::string* location_file, i32* location_index,
                                        bool* location_known) {
    if (location_known) *location_known = true;
    if (directory) return plain_icon_index(path, directory, open, location_file, location_index);
    const std::string handler = lower(association_icon_handler(path));
    // A shortcut's icon (tools/oracle_probe/shgfi_link_icon_probe ->
    // tests/oracle_data/shgfi_link_icon_probe{32,64}.expected); only an
    // existing file goes through its icon handler.
    static thread_local int depth = 0;
    if ((handler == kClsidShellLink || handler == kClsidInternetShortcut) && depth < 4 &&
        m_vfs.stat(path).is_ok()) {
        const auto bytes = read_whole(m_vfs, path);
        if (bytes) {
            struct Depth { Depth() { ++depth; } ~Depth() { --depth; } } guard;
            if (handler == kClsidShellLink) return link_icon_index(*bytes, location_file, location_index,
                                                                   location_known);
            return url_icon_index(*bytes, location_file, location_index);
        }
    }
    if (!handler.empty() && handler != kClsidShellLink && handler != kClsidInternetShortcut)
        note_once("a third-party shellex\\IconHandler (the class's DefaultIcon is used)");
    return plain_icon_index(path, directory, open, location_file, location_index);
}

i32 ShellPathManager::link_icon_index(const std::vector<u8>& bytes, std::string* location_file,
                                      i32* location_index, bool* location_known) {
    usize at = 0;
    const ole32::shell_link::Reader reader = [&](u8* out, usize size) {
        const usize n = std::min(size, bytes.size() - at);
        if (n != 0) std::memcpy(out, bytes.data() + at, n);
        at += n;
        return n;
    };
    ole32::shell_link::LinkData link;
    std::string unresolved;
    (void)ole32::shell_link::read_link(reader, link, unresolved);
    // IconLocation wins (b_icon, c_envicon: environment strings are expanded
    // for the icon, i_negicon: a negative index is a resource id, k_icononly:
    // no target needed). SHGFI_ICONLOCATION reports the stored text and index.
    if ((link.flags & ole32::shell_link::kHasIconLocation) != 0 && !link.icon_location.empty()) {
        const std::string file = expand_environment(link.icon_location);
        const i32 index = plain_icon_index(std::string(kIconSourcePrefix) + file + "," +
                                               std::to_string(link.icon_index),
                                           false, false, nullptr, nullptr);
        if (location_file) *location_file = link.icon_location;
        if (location_index) *location_index = link.icon_index;
        return index;
    }
    // No LinkTargetIDList (g_relabs, h_relrel: RelativePath only): GetPath is
    // empty and the icon is the unknown-file icon (image 0); SHGFI_ICONLOCATION
    // names no file and leaves iIcon alone.
    if (link.target.empty()) {
        if (location_known) *location_known = false;
        if (location_file) location_file->clear();
        return plain_icon_index(std::string(kIconSourcePrefix) + ",0", false, false, nullptr, nullptr);
    }
    // Otherwise the target's own icon (a_plain, d_text, e_folder); a target
    // that is gone shows its type's icon (f_gone: the generic program icon).
    const auto info = m_vfs.stat(link.target);
    const bool directory = info.is_ok() && (static_cast<u32>(info.value().attributes) & 0x10u) != 0;
    std::string target_file;
    i32 target_index = 0;
    const i32 index = plain_icon_index(link.target, directory, false, &target_file, &target_index);
    // SHGFI_ICONLOCATION: a folder target reports the folder's location
    // (e_folder), a program "" and 0 (a_plain, f_gone), any other file ""
    // and its system image index (d_text).
    const std::string target_lower = lower(link.target);
    const bool program = target_lower.size() > 4 && target_lower.compare(target_lower.size() - 4, 4, ".exe") == 0;
    if (location_file) *location_file = directory ? target_file : std::string();
    if (location_index) *location_index = directory ? target_index : program ? 0 : index;
    return index;
}

i32 ShellPathManager::url_icon_index(const std::vector<u8>& bytes, std::string* location_file,
                                     i32* location_index) {
    const UrlShortcut url = parse_url_shortcut(bytes);
    // IconFile with IconIndex: that icon, the file taken literally (u1_icon;
    // u4_envicon: %SystemRoot% is not expanded and the unknown-file icon
    // shows). SHGFI_ICONLOCATION then names "" and 0.
    if (!url.icon_file.empty() && url.icon_index) {
        if (location_file) location_file->clear();
        if (location_index) *location_index = 0;
        return plain_icon_index(std::string(kIconSourcePrefix) + url.icon_file + "," +
                                    std::to_string(*url.icon_index),
                                false, false, nullptr, nullptr);
    }
    // Otherwise (u2_plain, u3_noindex: IconFile alone is ignored) the URL
    // scheme's handler icon, which SHGFI_ICONLOCATION names.
    std::string scheme;
    if (const usize colon = url.url.find(':'); colon != std::string::npos) scheme = lower(url.url.substr(0, colon));
    if (auto location = url_scheme_icon_location(scheme)) {
        if (location_file) *location_file = location->first;
        if (location_index) *location_index = location->second;
        return plain_icon_index(std::string(kIconSourcePrefix) + location->first + "," +
                                    std::to_string(location->second),
                                false, false, nullptr, nullptr);
    }
    note_once("an Internet shortcut whose URL scheme has no handler icon (Windows shows url.dll's)");
    if (location_file) location_file->clear();
    if (location_index) *location_index = 0;
    return plain_icon_index(std::string(kIconSourcePrefix) + ",0", false, false, nullptr, nullptr);
}

u64 ShellPathManager::file_info_icons(Marshaler& m, const std::string& path, bool directory, u32 flags,
                                      GuestAddr psfi, bool ansi) {
    if (flags & SHGFI_SELECTED) note_once("SHGFI_SELECTED (the icon is not blended)");
    if (flags & SHGFI_SHELLICONSIZE) note_once("SHGFI_SHELLICONSIZE (the standard 16/32 sizes are used)");
    std::string location;
    i32 location_index = 0;
    bool location_known = true;
    const i32 index = system_icon_index(path, directory, (flags & SHGFI_OPENICON) != 0, &location, &location_index,
                                        &location_known);
    if (index < 0) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        return 0;
    }
    const bool x64 = m.cpu_is_64bit();
    const u32 ptr = x64 ? 8u : 4u;
    const GuestAddr iicon_at = psfi + ptr;
    const GuestAddr display_at = psfi + ptr + 8;
    const bool small = (flags & SHGFI_SMALLICON) != 0;
    u64 result = 1;
    // The link overlay (shgfi_overlay_probe): a shortcut type's icon has it
    // with plain SHGFI_ICON, SHGFI_LINKOVERLAY adds it to any icon;
    // SHGFI_ADDOVERLAYS applies the overlay handlers' overlays, of which
    // the link overlay is the only one Vitreo registers (no shell icon
    // overlay handlers run). SHGFI_OVERLAYINDEX with SHGFI_ICON puts the
    // overlay in bits 24-31 of iIcon, only when there is one; with
    // SHGFI_SYSICONINDEX alone iIcon stays the bare index.
    // A shortcut that does not exist gets none (missing.lnk with
    // SHGFI_USEFILEATTRIBUTES: no link overlay).
    const bool link = (flags & SHGFI_LINKOVERLAY) != 0 ||
                      (!directory && association_is_shortcut(path) && m_vfs.stat(path).is_ok());
    const u32 overlay = link && system_image_list(small) != 0 &&
                                m_comctl32_manager->image_lists().overlay_image(system_image_list(small), kLinkOverlay) >= 0
                            ? static_cast<u32>(kLinkOverlay) : 0u;
    if (link && overlay == 0 && (flags & SHGFI_ICON)) note_once("link overlay image unavailable from the host");
    if (flags & (SHGFI_SYSICONINDEX | SHGFI_ICON)) {
        u32 iicon = static_cast<u32>(index);
        if ((flags & SHGFI_ICON) && (flags & SHGFI_OVERLAYINDEX) && overlay != 0) iicon |= overlay << 24;
        (void)m.write_u32(iicon_at, iicon);
    }
    if (flags & SHGFI_ICON) {
        // ILD_* INDEXTOOVERLAYMASK(n) = n << 8.
        const u32 hicon = m_comctl32_manager->image_list_get_icon(system_image_list(small), index, overlay << 8);
        (void)m.write_ptr(psfi, hicon);
    }
    if (flags & SHGFI_ICONLOCATION) {
        // The file holding the icon and its index; host icons have no file.
        if (location.empty() && directory)
            note_once("SHGFI_ICONLOCATION for folders/drives (Windows names imageres.dll; Vitreo's "
                      "folder icon is the host's and has no icon file)");
        if (location_known) (void)m.write_u32(iicon_at, static_cast<u32>(location_index));
        if (ansi) {
            std::string a = location.substr(0, 259);
            (void)m.memory().write_bytes(display_at, reinterpret_cast<const u8*>(a.data()), a.size());
            (void)m.write_u8(display_at + a.size(), 0);
        } else {
            (void)m.write_wide_string(display_at, location.substr(0, 259));
        }
    }
    if (flags & SHGFI_SYSICONINDEX) result = system_image_list(small);
    return result;
}

} // namespace vitreo::winapi::shell32
