// SPDX-License-Identifier: LGPL-2.1-only

/// @file shell_extract_icon.cpp
/// @brief ExtractIconW / ExtractIconExW / ExtractIconExA.
///
/// Learn (ExtractIcon, ExtractIconEx): the icons of an executable, DLL or
/// .ico file. nIconIndex counts RT_GROUP_ICON resources from 0, -1 asks for
/// the count, and any other negative value names the resource identifier
/// -nIconIndex. ExtractIcon makes an SM_CXICON (32) icon; ExtractIconEx a
/// large (32) and a small (SM_CXSMICON, 16) one per group. Measured on
/// Windows 11 (tools/oracle_probe/wine_staples_lib_probe.c, extracticon /
/// extracticonex, x86 = x64; fixture tools/oracle_probe/wine_staples_icons):
///  * groups count in resource-directory order, named groups first
///    (dll_0 is the NAMED group, dll_1 group 1);
///  * an .ico file holds one icon whatever its image count (ico_count 1);
///    index 0 or any resource identifier selects it (ico_0, ico_id3);
///  * a missing file: NULL / ERROR_FILE_NOT_FOUND (ExtractIconEx: UINT_MAX
///    when arrays were given, 0 for a count query); an empty or NULL name:
///    NULL / ERROR_INVALID_PARAMETER; a file that is neither (plain.txt):
///    NULL and 0 icons with the last error 0 -- not the 1 Learn promises;
///  * ExtractIconEx with nIcons 0 returns UINT_MAX and touches nothing
///    (ex_n0); with neither array it returns the count whatever the index
///    (ex_none); index -1 with arrays clears nIcons entries of each and
///    returns the count; slots past the last icon are NULL (ex_from1);
///  * with one array only, Windows fills it with large/small pairs of each
///    icon, the small array with two small icons per group (ex_large_only,
///    ex_small_only), and counts every handle written.
/// Divergences: success sets the
/// last error to 0 (Windows leaves 0x3b02, ERROR_MRM_MAP_NOT_FOUND, from its
/// MUI resource lookup); with both arrays and fewer icons than nIcons the
/// extra slots are NULL and only real icons are counted (Windows repeats a
/// small icon there, ex_beyond / ex_id5); a .bmp file, which Windows turns
/// into an icon, fails loudly.

#include "winapi/system/shell32/shell_paths.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "capsule/vfs/vfs.hpp"

#include <array>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline shell32 {

namespace {

constexpr u32 kLargeIcon = 32;  // SM_CXICON
constexpr u32 kSmallIcon = 16;  // SM_CXSMICON
constexpr u32 kLoadLibraryAsDatafile = 0x00000002;

struct IconSource {
    enum class Kind { Missing, Invalid, NotIcons, Ico, Pe, Bitmap } kind = Kind::Missing;
    std::vector<u8> ico;  ///< a whole .ico file
    GuestAddr handle = 0;  ///< the data-file mapping of a PE
    GuestAddr image_base = 0;
    u32 rsrc_rva = 0, rsrc_size = 0;
    std::vector<windowing::ResourceNameId> groups;
    [[nodiscard]] u32 count() const {
        return kind == Kind::Ico ? 1u : kind == Kind::Pe ? static_cast<u32>(groups.size()) : 0u;
    }
};

} // namespace

/// Identify @p path and map it when it is an image. The caller releases
/// IconSource::handle with free_library.
static IconSource open_icon_source(capsule::Vfs& vfs, ModuleManager* modules, GuestMemory& memory,
                                   const std::string& path) {
    IconSource src;
    if (path.empty()) {
        src.kind = IconSource::Kind::Invalid;
        return src;
    }
    auto file = vfs.open(path, capsule::AccessMode::Read, capsule::ShareMode::All,
                         capsule::CreationDisposition::OpenExisting);
    if (file.is_err()) return src;  // Missing
    std::vector<u8> bytes(4096);
    std::vector<u8> all;
    for (;;) {
        auto got = vfs.read(file.value(), bytes);
        if (got.is_err() || got.value() == 0) break;
        all.insert(all.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(got.value()));
        if (all.size() > (64u << 20)) break;
    }
    (void)vfs.close(file.value());
    if (all.size() >= 6 && all[0] == 0 && all[1] == 0 && all[2] == 1 && all[3] == 0 &&
        (all[4] != 0 || all[5] != 0)) {
        src.kind = IconSource::Kind::Ico;
        src.ico = std::move(all);
        return src;
    }
    if (all.size() >= 2 && all[0] == 'B' && all[1] == 'M') {
        src.kind = IconSource::Kind::Bitmap;
        return src;
    }
    if (all.size() < 2 || all[0] != 'M' || all[1] != 'Z' || modules == nullptr) {
        src.kind = IconSource::Kind::NotIcons;
        return src;
    }
    src.handle = modules->load_as_data_file(path, kLoadLibraryAsDatafile);
    if (src.handle == 0 ||
        !modules->resource_directory_for_base(src.handle, src.rsrc_rva, src.rsrc_size, &src.image_base)) {
        src.kind = IconSource::Kind::NotIcons;
        return src;
    }
    src.kind = IconSource::Kind::Pe;
    src.groups = windowing::enumerate_resource_names(memory, src.image_base, src.rsrc_rva, src.rsrc_size,
                                                     windowing::RT::GROUP_ICON, false, nullptr, 0);
    return src;
}

/// An HICON of group @p group of @p src at @p size, or 0.
static u32 make_icon(GuestMemory& memory, ResourceManager& resources, const IconSource& src, u32 group,
                     u32 size) {
    std::vector<u8> ico;
    if (src.kind == IconSource::Kind::Ico) {
        ico = src.ico;
    } else if (src.kind == IconSource::Kind::Pe && group < src.groups.size()) {
        const auto& g = src.groups[group];
        ico = g.is_id ? windowing::extract_icon_by_group_id(memory, src.image_base, src.rsrc_rva,
                                                            src.rsrc_size, g.id)
                      : windowing::extract_icon_by_group_name(memory, src.image_base, src.rsrc_rva,
                                                              src.rsrc_size, g.name.data(),
                                                              static_cast<u16>(g.name.size()));
    }
    if (ico.empty()) return 0;
    return resources.register_icon_image(std::move(ico), std::nullopt, static_cast<i32>(size),
                                         static_cast<i32>(size));
}

/// The group position nIconIndex selects: an index, or a resource identifier
/// for a negative value other than -1. nullopt when there is none.
static std::optional<u32> select_group(const IconSource& src, i32 index) {
    if (index >= 0) {
        if (static_cast<u32>(index) < src.count()) return static_cast<u32>(index);
        return std::nullopt;
    }
    if (src.kind == IconSource::Kind::Ico) return 0u;
    const u32 id = static_cast<u32>(-static_cast<i64>(index));
    for (u32 i = 0; i < src.groups.size(); ++i) {
        if (src.groups[i].is_id && src.groups[i].id == id) return i;
    }
    return std::nullopt;
}

static void report_bitmap_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!ExtractIcon: icon from a .bmp file\n");
    });
}

u64 ShellPathManager::extract_icon(const std::string& path, bool path_given, u32 index) {
    if (!path_given || m_icon_resources == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    IconSource src = open_icon_source(m_vfs, m_icon_modules, m_memory, path);
    const auto release = [&] {
        if (src.handle != 0 && m_icon_modules != nullptr) (void)m_icon_modules->free_library(src.handle);
    };
    switch (src.kind) {
    case IconSource::Kind::Invalid:
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    case IconSource::Kind::Missing:
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        return 0;
    case IconSource::Kind::Bitmap:
        report_bitmap_once();
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    default:
        break;
    }
    u64 result = 0;
    if (index == 0xFFFFFFFFu) {
        result = src.count();
    } else if (const auto group = select_group(src, static_cast<i32>(index))) {
        result = make_icon(m_memory, *m_icon_resources, src, *group, kLargeIcon);
    }
    release();
    set_last_error(error_codes::ERROR_SUCCESS);
    return result;
}

u32 ShellPathManager::extract_icon_ex(Marshaler& m, const std::string& path, bool path_given, i32 index,
                                      GuestAddr large, GuestAddr small, u32 count) {
    constexpr u32 kAll = 0xFFFFFFFFu;
    const bool arrays = large != 0 || small != 0;
    if (arrays && count == 0) return kAll;  // ex_n0: nothing touched
    const auto clear = [&](u32 from) {
        for (u32 i = from; i < count; ++i) {
            if (large != 0) (void)m.write_ptr(large + static_cast<GuestAddr>(i) * (m.cpu_is_64bit() ? 8u : 4u), 0);
            if (small != 0) (void)m.write_ptr(small + static_cast<GuestAddr>(i) * (m.cpu_is_64bit() ? 8u : 4u), 0);
        }
    };
    if (!path_given || m_icon_resources == nullptr) {
        if (arrays) clear(0);
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return arrays ? kAll : 0u;
    }
    IconSource src = open_icon_source(m_vfs, m_icon_modules, m_memory, path);
    const auto release = [&] {
        if (src.handle != 0 && m_icon_modules != nullptr) (void)m_icon_modules->free_library(src.handle);
    };
    if (src.kind == IconSource::Kind::Missing || src.kind == IconSource::Kind::Invalid) {
        if (arrays) clear(0);
        set_last_error(src.kind == IconSource::Kind::Missing ? error_codes::ERROR_FILE_NOT_FOUND
                                                             : error_codes::ERROR_INVALID_PARAMETER);
        return arrays ? kAll : 0u;
    }
    if (src.kind == IconSource::Kind::Bitmap) {
        report_bitmap_once();
        if (arrays) clear(0);
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return arrays ? kAll : 0u;
    }
    u32 result = 0;
    if (!arrays || index == -1) {
        if (arrays) clear(0);
        result = src.count();
    } else if (const auto first = select_group(src, index)) {
        const auto put = [&](GuestAddr array, u32 slot, u32 group, u32 size) {
            const u32 h = group < src.count() ? make_icon(m_memory, *m_icon_resources, src, group, size) : 0;
            (void)m.write_ptr(array + static_cast<GuestAddr>(slot) * (m.cpu_is_64bit() ? 8u : 4u), h);
            return h != 0;
        };
        if (large != 0 && small != 0) {
            for (u32 i = 0; i < count; ++i) {
                const bool got = put(large, i, *first + i, kLargeIcon);
                (void)put(small, i, *first + i, kSmallIcon);
                result += got ? 1u : 0u;
            }
        } else {
            // One array: the large and small icon of each group in turn, or
            // two small ones.
            const GuestAddr array = large != 0 ? large : small;
            for (u32 slot = 0; slot < count; ++slot) {
                const u32 size = large != 0 && (slot & 1u) == 0 ? kLargeIcon : kSmallIcon;
                result += put(array, slot, *first + slot / 2, size) ? 1u : 0u;
            }
        }
    } else {
        clear(0);
    }
    release();
    set_last_error(error_codes::ERROR_SUCCESS);
    return result;
}

// HICON ExtractAssociatedIconW(HINSTANCE, LPWSTR pszIconPath, WORD* piIcon)
// Learn: the indexed icon of the file itself, else an icon of the file's
// associated executable. Measured on Windows 11 (wine_staples_batch2_probe
// "-- ExtractAssociatedIconW", x86 = x64):
//  * an executable or DLL with an icon at *piIcon returns it; pszIconPath and
//    *piIcon are left as they were (exe0, dll_with_icons);
//  * any other file returns the icon of its type and leaves both buffers as
//    they were (txt_assoc, directory, unknown_ext, dll_no_icons,
//    exe_idx_past_end) -- Windows 11 no longer writes the associated
//    executable's path into pszIconPath, although Learn says it does;
//  * a file that does not exist, and a NULL pszIconPath, set *piIcon to 2 and
//    still return an icon (missing_exe, missing_txt, null_path); an empty
//    path leaves *piIcon alone.
// The type's icon is the class's DefaultIcon or the icon of its default
// verb's program (association_icon_location). A type with neither gets
// Windows' generic document/application icon from shell32's own resources;
// Vitreo ships no Windows icon set, so that case fails loudly (NULL).
u64 ShellPathManager::extract_associated_icon(Marshaler& m, GuestAddr path_ptr, GuestAddr index_ptr) {
    const std::string path = path_ptr != 0 ? m.read_wide_string(path_ptr, 32768).value_or("")
                                           : std::string{};
    const u16 index = index_ptr != 0 ? m.read_u16(index_ptr).value_or(0) : 0;
    if (!path.empty()) {
        if (const u64 icon = extract_icon(path, true, index); icon != 0) return icon;
    }
    const bool exists = !path.empty() && m_vfs.stat(path).is_ok();
    if (!exists && (path_ptr == 0 || !path.empty()) && index_ptr != 0) {
        (void)m.write_u16(index_ptr, 2);
    }
    if (!path.empty()) {
        if (const auto location = association_icon_location(path)) {
            const u64 icon = extract_icon(location->first, true, static_cast<u32>(location->second));
            if (icon != 0) return icon;
        }
    }
    static std::once_flag once;
    std::call_once(once, [] {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!ExtractAssociatedIconW: generic "
                             "file-type icon (no Windows stock icon set)\n");
    });
    set_last_error(exists || path.empty() ? error_codes::ERROR_NOT_SUPPORTED
                                          : error_codes::ERROR_FILE_NOT_FOUND);
    return 0;
}

} // namespace vitreo::winapi::shell32
