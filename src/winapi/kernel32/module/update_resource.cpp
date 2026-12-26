// SPDX-License-Identifier: LGPL-2.1-only

/// @file update_resource.cpp
/// @brief BeginUpdateResourceA/W, UpdateResourceA/W, EndUpdateResourceA/W:
///        rewriting a PE file's resource section.
///
/// Learn (winbase.h BeginUpdateResource, UpdateResource, EndUpdateResource):
/// Begin opens a PE file for update (optionally dropping its resources),
/// UpdateResource accumulates additions, replacements and deletions (lpData
/// NULL and cb 0 delete), and EndUpdateResource writes them, or discards
/// them when fDiscard is TRUE.
///
/// The exact file Windows writes is measured on Windows 11 for PE32 and
/// PE32+ images, from x86 and x64 callers alike
/// (tools/oracle_probe/update_resource_probe.c,
/// tests/oracle_data/update_resource_probe{32,64}.expected):
///  - The whole resource section is rebuilt, even when nothing changed. Its
///    layout: every IMAGE_RESOURCE_DIRECTORY breadth first (root, the type
///    directories, the name directories; Characteristics 0, TimeDateStamp 0,
///    version 4.0), then the IMAGE_RESOURCE_DATA_ENTRYs (CodePage 1252,
///    Reserved 0) in tree order, then the name strings (the type names, then
///    the resource names, in tree order; WORD length + UTF-16, no
///    terminator), zero padding to 4 bytes, then each resource's data padded
///    to 4 bytes with the first bytes of "PAD". Named entries precede IDs;
///    names sort by ordinal UTF-16 value, IDs and languages ascending.
///  - UpdateResource stores a string type or name with ASCII a-z upper-cased
///    and does not turn "#258" into an ID; a NULL lpType / lpName is ID 0.
///  - The section's VirtualSize (and the resource data directory size) is the
///    4-aligned end of that layout; its SizeOfRawData is that rounded up to
///    FileAlignment, the rest filled with "PADDINGXXPADDING" repeated.
///  - An image without a resource section gets a new last section ".rsrc"
///    (0x40000040) after every other section, in file and memory.
///  - Sections after the resource section keep their gap: their file offsets
///    move by the change in its raw size and their RVAs by the change in its
///    SectionAlignment-rounded extent; the base-relocation data directory
///    follows its section, no other data directory is touched.
///  - SizeOfImage is recomputed from the last section, SizeOfInitializedData
///    is the raw size of every IMAGE_SCN_CNT_INITIALIZED_DATA section;
///    SizeOfCode, CheckSum and TimeDateStamp are kept. Bytes after the last
///    section (an overlay) are dropped.
///  - Errors: Begin with a NULL or empty name -> ERROR_INVALID_PARAMETER; a
///    missing file -> ERROR_FILE_NOT_FOUND; a read-only file ->
///    ERROR_WRITE_PROTECT; a file another handle holds without sharing ->
///    ERROR_SHARING_VIOLATION; an empty file -> ERROR_FILE_INVALID; not a PE
///    image -> ERROR_BAD_EXE_FORMAT. UpdateResource with an unknown handle,
///    or lpData NULL / cb 0 without the other -> ERROR_INVALID_PARAMETER;
///    deleting a resource that does not exist -> ERROR_INVALID_PARAMETER and
///    the update is spoiled: every later UpdateResource and the committing
///    EndUpdateResource fail with ERROR_INTERNAL_ERROR and the file is left
///    alone. EndUpdateResource with NULL -> ERROR_INVALID_PARAMETER, with an
///    unknown handle -> ERROR_INVALID_HANDLE; a file another handle has open
///    when it commits -> ERROR_OPEN_FAILED. Every success sets the last
///    error to 0.
/// x64 Windows dereferences a bogus update handle (an access violation);
/// x86 Windows reports it as above, which is what both bitnesses do here.
/// Not handled: a resource directory that does not start its section, or an
/// image with no room for one more section header, fails EndUpdateResource
/// with ERROR_INVALID_DATA and a one-time UNIMPLEMENTED line. Restrictions
/// for language-neutral / .mui files (RC Config data) are not modelled: such
/// a file is updated like any other.

#include "winapi/kernel32/module/update_resource.hpp"

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "capsule/vfs/vfs.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::update_resource {

namespace {

u16 rd16(std::span<const u8> b, usize at) { return static_cast<u16>(b[at] | (b[at + 1] << 8)); }
u32 rd32(std::span<const u8> b, usize at) {
    return static_cast<u32>(b[at]) | (static_cast<u32>(b[at + 1]) << 8) |
           (static_cast<u32>(b[at + 2]) << 16) | (static_cast<u32>(b[at + 3]) << 24);
}
void wr16(std::vector<u8>& b, usize at, u32 v) {
    b[at] = static_cast<u8>(v);
    b[at + 1] = static_cast<u8>(v >> 8);
}
void wr32(std::vector<u8>& b, usize at, u32 v) {
    wr16(b, at, v & 0xFFFF);
    wr16(b, at + 2, v >> 16);
}
u32 align_up(u32 v, u32 a) { return a == 0 ? v : (v + a - 1) / a * a; }

constexpr u32 IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040;
constexpr u32 kResourceDirectory = 2;
constexpr u32 kRelocationDirectory = 5;

struct Section {
    usize header = 0;  ///< file offset of the IMAGE_SECTION_HEADER
    u32 virtual_size = 0, va = 0, raw_size = 0, raw_ptr = 0, characteristics = 0;
    [[nodiscard]] u32 extent() const { return virtual_size != 0 ? virtual_size : raw_size; }
};

struct Layout {
    usize coff = 0, opt = 0, data_dirs = 0, section_table = 0;
    u32 dir_count = 0, section_alignment = 0, file_alignment = 0, size_of_headers = 0;
    u16 opt_size = 0;
    std::vector<Section> sections;
};

std::optional<Layout> read_layout(std::span<const u8> b) {
    if (b.size() < 0x40 || rd16(b, 0) != 0x5A4D) return std::nullopt;
    const u32 lfanew = rd32(b, 0x3C);
    if (lfanew > b.size() || b.size() - lfanew < 24 || rd32(b, lfanew) != 0x00004550u) return std::nullopt;
    Layout l;
    l.coff = lfanew + 4;
    const u16 nsec = rd16(b, l.coff + 2);
    l.opt_size = rd16(b, l.coff + 16);
    l.opt = l.coff + 20;
    if (b.size() < l.opt + 2) return std::nullopt;
    const u16 magic = rd16(b, l.opt);
    const bool pe64 = magic == 0x20B;
    if (!pe64 && magic != 0x10B) return std::nullopt;
    const usize min_opt = pe64 ? 112 : 96;
    if (l.opt_size < min_opt || b.size() < l.opt + l.opt_size) return std::nullopt;
    l.section_alignment = rd32(b, l.opt + 32);
    l.file_alignment = rd32(b, l.opt + 36);
    l.size_of_headers = rd32(b, l.opt + 60);
    l.dir_count = rd32(b, l.opt + (pe64 ? 108 : 92));
    l.data_dirs = l.opt + min_opt;
    if (l.file_alignment == 0 || l.section_alignment == 0 || l.dir_count <= kResourceDirectory ||
        l.data_dirs + 8ull * std::min<u32>(l.dir_count, 16) > l.opt + l.opt_size) {
        return std::nullopt;
    }
    l.section_table = l.opt + l.opt_size;
    if (b.size() < l.section_table + 40ull * nsec) return std::nullopt;
    for (u16 i = 0; i < nsec; ++i) {
        Section s;
        s.header = l.section_table + 40ull * i;
        s.virtual_size = rd32(b, s.header + 8);
        s.va = rd32(b, s.header + 12);
        s.raw_size = rd32(b, s.header + 16);
        s.raw_ptr = rd32(b, s.header + 20);
        s.characteristics = rd32(b, s.header + 36);
        l.sections.push_back(s);
    }
    return l;
}

std::optional<usize> rva_to_offset(const Layout& l, std::span<const u8> b, u32 rva, u32 size) {
    for (const Section& s : l.sections) {
        if (rva >= s.va && rva - s.va < std::max(s.extent(), s.raw_size)) {
            const u64 delta = rva - s.va;
            if (delta + size > s.raw_size) return std::nullopt;
            const u64 off = s.raw_ptr + delta;
            if (off + size > b.size()) return std::nullopt;
            return static_cast<usize>(off);
        }
    }
    return std::nullopt;
}

/// The section that holds the resource directory, if any.
std::optional<usize> resource_section(const Layout& l, std::span<const u8> b) {
    const u32 rva = rd32(b, l.data_dirs + 8 * kResourceDirectory);
    if (rva == 0) return std::nullopt;
    for (usize i = 0; i < l.sections.size(); ++i) {
        const Section& s = l.sections[i];
        if (rva >= s.va && rva - s.va < std::max(s.extent(), s.raw_size)) return i;
    }
    return std::nullopt;
}

bool read_entry_id(std::span<const u8> b, usize dir_base, usize limit, u32 name_field, ResId& out) {
    if ((name_field & 0x80000000u) == 0) {
        out.is_name = false;
        out.id = static_cast<u16>(name_field);
        return true;
    }
    const usize at = dir_base + (name_field & 0x7FFFFFFFu);
    if (at + 2 > limit) return false;
    const u16 len = rd16(b, at);
    if (at + 2 + 2ull * len > limit) return false;
    out.is_name = true;
    out.name.clear();
    for (u16 i = 0; i < len; ++i) out.name.push_back(static_cast<char16_t>(rd16(b, at + 2 + 2ull * i)));
    return true;
}

/// Read the three-level resource tree at @p dir_off (the section's file
/// offset of the root directory).
bool read_tree(const Layout& l, std::span<const u8> b, usize root, usize limit, TypeMap& out) {
    auto entries = [&](usize dir, u32& count) -> bool {
        if (dir + 16 > limit) return false;
        count = static_cast<u32>(rd16(b, dir + 12)) + rd16(b, dir + 14);
        return dir + 16 + 8ull * count <= limit;
    };
    u32 types = 0;
    if (!entries(root, types)) return false;
    for (u32 t = 0; t < types; ++t) {
        const usize te = root + 16 + 8ull * t;
        ResId type;
        if (!read_entry_id(b, root, limit, rd32(b, te), type)) return false;
        const u32 to = rd32(b, te + 4);
        if ((to & 0x80000000u) == 0) return false;
        const usize name_dir = root + (to & 0x7FFFFFFFu);
        u32 names = 0;
        if (!entries(name_dir, names)) return false;
        for (u32 n = 0; n < names; ++n) {
            const usize ne = name_dir + 16 + 8ull * n;
            ResId name;
            if (!read_entry_id(b, root, limit, rd32(b, ne), name)) return false;
            const u32 no = rd32(b, ne + 4);
            if ((no & 0x80000000u) == 0) return false;
            const usize lang_dir = root + (no & 0x7FFFFFFFu);
            u32 langs = 0;
            if (!entries(lang_dir, langs)) return false;
            for (u32 g = 0; g < langs; ++g) {
                const usize ge = lang_dir + 16 + 8ull * g;
                const u16 lang = static_cast<u16>(rd32(b, ge));
                const u32 lo = rd32(b, ge + 4);
                if ((lo & 0x80000000u) != 0) return false;
                const usize data_entry = root + lo;
                if (data_entry + 16 > limit) return false;
                const u32 data_rva = rd32(b, data_entry);
                const u32 data_size = rd32(b, data_entry + 4);
                auto data_off = rva_to_offset(l, b, data_rva, data_size);
                if (!data_off) return false;
                out[type][name][lang] = std::vector<u8>(b.begin() + static_cast<std::ptrdiff_t>(*data_off),
                                                        b.begin() + static_cast<std::ptrdiff_t>(*data_off + data_size));
            }
        }
    }
    return true;
}

std::u16string upcase_ascii(std::u16string_view s) {
    std::u16string r(s);
    for (char16_t& c : r) {
        if (c >= u'a' && c <= u'z') c = static_cast<char16_t>(c - u'a' + u'A');
    }
    return r;
}

}  // namespace

bool ResIdLess::operator()(const ResId& a, const ResId& b) const {
    if (a.is_name != b.is_name) return a.is_name;  // names first
    if (!a.is_name) return a.id < b.id;
    return upcase_ascii(a.name) < upcase_ascii(b.name);
}

std::u16string upcase_name(std::u16string_view name) { return upcase_ascii(name); }

std::optional<Image> open_image(std::vector<u8> bytes, bool delete_existing, OpenError* error) {
    auto fail = [error](OpenError e) {
        if (error != nullptr) *error = e;
        return std::nullopt;
    };
    if (bytes.empty()) return fail(OpenError::EmptyFile);
    auto layout = read_layout(bytes);
    if (!layout) return fail(OpenError::NotAnImage);
    Image image;
    if (!delete_existing) {
        if (auto r = resource_section(*layout, bytes)) {
            const Section& s = layout->sections[*r];
            const u32 rva = rd32(bytes, layout->data_dirs + 8 * kResourceDirectory);
            auto root = rva_to_offset(*layout, bytes, rva, 16);
            const usize limit = std::min<usize>(bytes.size(), static_cast<usize>(s.raw_ptr) + s.raw_size);
            if (!root || !read_tree(*layout, bytes, *root, limit, image.resources)) {
                return fail(OpenError::NotAnImage);
            }
        }
    }
    image.bytes = std::move(bytes);
    return image;
}

void put(TypeMap& tree, const ResId& type, const ResId& name, u16 lang, std::vector<u8> data) {
    tree[type][name][lang] = std::move(data);
}

bool erase(TypeMap& tree, const ResId& type, const ResId& name, u16 lang) {
    auto t = tree.find(type);
    if (t == tree.end()) return false;
    auto n = t->second.find(name);
    if (n == t->second.end()) return false;
    if (n->second.erase(lang) == 0) return false;
    if (n->second.empty()) t->second.erase(n);
    if (t->second.empty()) tree.erase(t);
    return true;
}

std::optional<std::vector<u8>> write_image(const Image& image, const TypeMap& tree) {
    const std::vector<u8>& in = image.bytes;
    auto layout_opt = read_layout(in);
    if (!layout_opt) return std::nullopt;
    Layout l = *layout_opt;
    const std::optional<usize> rsrc = resource_section(l, in);
    if (rsrc && l.sections[*rsrc].va != rd32(in, l.data_dirs + 8 * kResourceDirectory)) return std::nullopt;

    // ---- the resource section's contents (offsets relative to its start) ----
    usize dirs_size = 16 + 8 * tree.size();
    usize leaf_count = 0;
    for (const auto& [type, names] : tree) {
        dirs_size += 16 + 8 * names.size();
        for (const auto& [name, langs] : names) {
            dirs_size += 16 + 8 * langs.size();
            leaf_count += langs.size();
        }
    }
    const usize entries_at = dirs_size;
    const usize strings_at = entries_at + 16 * leaf_count;
    usize strings_size = 0;
    for (const auto& [type, names] : tree) {
        if (type.is_name) strings_size += 2 + 2 * type.name.size();
    }
    for (const auto& [type, names] : tree) {
        for (const auto& [name, langs] : names) {
            if (name.is_name) strings_size += 2 + 2 * name.name.size();
        }
    }
    usize data_at = (strings_at + strings_size + 3) & ~usize{3};
    usize total = data_at;
    for (const auto& [type, names] : tree) {
        for (const auto& [name, langs] : names) {
            for (const auto& [lang, data] : langs) total += (data.size() + 3) & ~usize{3};
        }
    }

    // ---- the new section table ----
    const u32 va = rsrc ? l.sections[*rsrc].va : 0;
    std::vector<Section> sections = l.sections;
    usize rsrc_index = 0;
    if (rsrc) {
        rsrc_index = *rsrc;
    } else {
        // A new last section, after every section in memory and in the file.
        const usize table_end = l.section_table + 40 * (sections.size() + 1);
        u32 first_raw = l.size_of_headers;
        for (const Section& s : sections) {
            if (s.raw_ptr != 0) first_raw = std::min(first_raw, s.raw_ptr);
        }
        if (table_end > first_raw || table_end > in.size()) return std::nullopt;
        Section s;
        s.header = l.section_table + 40 * sections.size();
        u32 va_end = align_up(l.size_of_headers, l.section_alignment);
        u32 raw_end = align_up(l.size_of_headers, l.file_alignment);
        for (const Section& o : sections) {
            va_end = std::max(va_end, align_up(o.va + o.extent(), l.section_alignment));
            if (o.raw_ptr != 0) raw_end = std::max(raw_end, align_up(o.raw_ptr + o.raw_size, l.file_alignment));
        }
        s.va = va_end;
        s.raw_ptr = raw_end;
        s.characteristics = 0x40000040u;
        sections.push_back(s);
        rsrc_index = sections.size() - 1;
    }
    Section& r = sections[rsrc_index];
    const u32 section_va = rsrc ? va : r.va;
    const u32 new_vsize = static_cast<u32>(total);
    const u32 new_raw = align_up(new_vsize, l.file_alignment);
    const i64 raw_delta = static_cast<i64>(new_raw) - static_cast<i64>(r.raw_size);
    const i64 va_delta = static_cast<i64>(align_up(new_vsize, l.section_alignment)) -
                         static_cast<i64>(align_up(r.extent(), l.section_alignment));
    const std::vector<Section> original = sections;
    r.virtual_size = new_vsize;
    r.raw_size = new_raw;
    for (usize i = rsrc_index + 1; i < sections.size(); ++i) {
        sections[i].va = static_cast<u32>(static_cast<i64>(sections[i].va) + va_delta);
        if (sections[i].raw_ptr != 0) {
            sections[i].raw_ptr = static_cast<u32>(static_cast<i64>(sections[i].raw_ptr) + raw_delta);
        }
    }

    // ---- build the section bytes ----
    std::vector<u8> sec(new_raw, 0);
    usize next_dir = 0;
    auto put_dir = [&sec](usize at, u16 named, u16 ids) {
        wr32(sec, at + 8, 0x00000004u);  // MajorVersion 4, MinorVersion 0
        wr16(sec, at + 12, named);
        wr16(sec, at + 14, ids);
    };
    auto count_named = [](const auto& m) {
        u16 n = 0;
        for (const auto& kv : m) n = static_cast<u16>(n + (kv.first.is_name ? 1 : 0));
        return n;
    };
    // Breadth first: root, then every type directory, then every name directory.
    const usize root = next_dir;
    next_dir += 16 + 8 * tree.size();
    std::vector<usize> type_dirs, name_dirs;
    for (const auto& [type, names] : tree) {
        type_dirs.push_back(next_dir);
        next_dir += 16 + 8 * names.size();
    }
    for (const auto& [type, names] : tree) {
        for (const auto& [name, langs] : names) {
            name_dirs.push_back(next_dir);
            next_dir += 16 + 8 * langs.size();
        }
    }
    // Strings: the type names, then the resource names.
    usize string_cursor = strings_at;
    auto put_string = [&](const std::u16string& s) {
        const usize at = string_cursor;
        wr16(sec, at, static_cast<u32>(s.size()));
        for (usize i = 0; i < s.size(); ++i) wr16(sec, at + 2 + 2 * i, s[i]);
        string_cursor += 2 + 2 * s.size();
        return at;
    };
    std::vector<usize> type_name_at, res_name_at;
    for (const auto& [type, names] : tree) type_name_at.push_back(type.is_name ? put_string(type.name) : 0);
    for (const auto& [type, names] : tree) {
        for (const auto& [name, langs] : names) res_name_at.push_back(name.is_name ? put_string(name.name) : 0);
    }
    put_dir(root, count_named(tree), static_cast<u16>(tree.size() - count_named(tree)));
    usize ti = 0, ni = 0, entry_cursor = entries_at, data_cursor = data_at;
    for (const auto& [type, names] : tree) {
        const usize te = root + 16 + 8 * ti;
        wr32(sec, te, type.is_name ? 0x80000000u | static_cast<u32>(type_name_at[ti]) : type.id);
        wr32(sec, te + 4, 0x80000000u | static_cast<u32>(type_dirs[ti]));
        put_dir(type_dirs[ti], count_named(names), static_cast<u16>(names.size() - count_named(names)));
        usize nj = 0;
        for (const auto& [name, langs] : names) {
            const usize ne = type_dirs[ti] + 16 + 8 * nj;
            wr32(sec, ne, name.is_name ? 0x80000000u | static_cast<u32>(res_name_at[ni]) : name.id);
            wr32(sec, ne + 4, 0x80000000u | static_cast<u32>(name_dirs[ni]));
            put_dir(name_dirs[ni], 0, static_cast<u16>(langs.size()));
            usize gk = 0;
            for (const auto& [lang, data] : langs) {
                const usize ge = name_dirs[ni] + 16 + 8 * gk;
                wr32(sec, ge, lang);
                wr32(sec, ge + 4, static_cast<u32>(entry_cursor));
                wr32(sec, entry_cursor, section_va + static_cast<u32>(data_cursor));
                wr32(sec, entry_cursor + 4, static_cast<u32>(data.size()));
                wr32(sec, entry_cursor + 8, 1252);
                entry_cursor += 16;
                std::copy(data.begin(), data.end(), sec.begin() + static_cast<std::ptrdiff_t>(data_cursor));
                static constexpr char kPad[] = "PAD";
                for (usize p = data.size(), k = 0; (p & 3) != 0; ++p, ++k) {
                    sec[data_cursor + p] = static_cast<u8>(kPad[k]);
                }
                data_cursor += (data.size() + 3) & ~usize{3};
                ++gk;
            }
            ++nj;
            ++ni;
        }
        ++ti;
    }
    static constexpr char kFill[] = "PADDINGXXPADDING";
    for (usize p = total, k = 0; p < sec.size(); ++p, ++k) sec[p] = static_cast<u8>(kFill[k % 16]);

    // ---- assemble the file ----
    usize file_size = l.size_of_headers;
    for (const Section& s : sections) {
        if (s.raw_ptr != 0) file_size = std::max<usize>(file_size, static_cast<usize>(s.raw_ptr) + s.raw_size);
    }
    std::vector<u8> out(file_size, 0);
    std::copy(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(std::min<usize>(l.size_of_headers, in.size())),
              out.begin());
    for (usize i = 0; i < sections.size(); ++i) {
        if (i == rsrc_index) continue;
        const Section& from = original[i];
        const Section& to = sections[i];
        if (from.raw_ptr == 0 || from.raw_size == 0) continue;
        const usize n = std::min<usize>(from.raw_size, in.size() > from.raw_ptr ? in.size() - from.raw_ptr : 0);
        std::copy(in.begin() + from.raw_ptr, in.begin() + static_cast<std::ptrdiff_t>(from.raw_ptr + n),
                  out.begin() + to.raw_ptr);
    }
    std::copy(sec.begin(), sec.end(), out.begin() + r.raw_ptr);

    // Headers.
    if (!rsrc) {
        wr16(out, l.coff + 2, static_cast<u32>(sections.size()));
        std::memcpy(out.data() + r.header, ".rsrc\0\0\0", 8);
    }
    u32 init_data = 0;
    u32 image_end = 0;
    for (const Section& s : sections) {
        wr32(out, s.header + 8, s.virtual_size);
        wr32(out, s.header + 12, s.va);
        wr32(out, s.header + 16, s.raw_size);
        wr32(out, s.header + 20, s.raw_ptr);
        wr32(out, s.header + 36, s.characteristics);
        if ((s.characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA) != 0) init_data += s.raw_size;
        image_end = std::max(image_end, s.va + s.extent());
    }
    wr32(out, l.opt + 8, init_data);
    wr32(out, l.opt + 56, align_up(image_end, l.section_alignment));
    wr32(out, l.data_dirs + 8 * kResourceDirectory, section_va);
    wr32(out, l.data_dirs + 8 * kResourceDirectory + 4, new_vsize);
    if (l.dir_count > kRelocationDirectory) {
        const usize reloc = l.data_dirs + 8 * kRelocationDirectory;
        const u32 reloc_rva = rd32(in, reloc);
        for (usize i = rsrc_index + 1; i < original.size(); ++i) {
            const Section& o = original[i];
            if (reloc_rva != 0 && reloc_rva >= o.va && reloc_rva - o.va < std::max(o.extent(), o.raw_size)) {
                wr32(out, reloc, static_cast<u32>(static_cast<i64>(reloc_rva) + va_delta));
                break;
            }
        }
    }
    return out;
}

}  // namespace vitreo::winapi::update_resource

namespace vitreo::winapi::inline kernel32 {

namespace {

namespace ur = update_resource;

constexpr u32 ERROR_INTERNAL_ERROR = 1359;
constexpr u32 ERROR_INVALID_DATA = 13;

struct UpdateSession {
    std::string path;
    ur::Image image;
    ur::TypeMap tree;
    bool spoiled = false;
};

std::mutex g_update_mutex;
std::unordered_map<GuestAddr, UpdateSession> g_update_sessions;

u32 vfs_error_code(capsule::VfsError e) { return vfs_error_to_win32(e); }

/// The guest's string as UTF-16 code units, unconverted (W) or from the
/// ANSI code page (A).
std::optional<std::u16string> read_res_string(Marshaler& m, GuestAddr at, bool wide) {
    std::u16string out;
    if (wide) {
        for (usize i = 0; i < 0x10000; ++i) {
            auto c = m.memory().read_u16(at + 2 * i);
            if (c.is_err()) return std::nullopt;
            if (c.value() == 0) return out;
            out.push_back(static_cast<char16_t>(c.value()));
        }
        return std::nullopt;
    }
    auto s = m.read_ansi_string(at);
    if (s.is_err()) return std::nullopt;
    return acp_to_utf16(s.value());
}

std::optional<ur::ResId> read_res_id(Marshaler& m, GuestAddr at, bool wide) {
    ur::ResId id;
    if (at <= 0xFFFF) {  // IS_INTRESOURCE (NULL is ID 0)
        id.id = static_cast<u16>(at);
        return id;
    }
    auto s = read_res_string(m, at, wide);
    if (!s) return std::nullopt;
    id.is_name = true;
    id.name = ur::upcase_name(*s);
    return id;
}

void unimplemented_once(const char* what) {
    static std::mutex mu;
    static std::vector<std::string> seen;
    std::lock_guard<std::mutex> lock(mu);
    if (std::find(seen.begin(), seen.end(), what) != seen.end()) return;
    seen.emplace_back(what);
    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!EndUpdateResource: %s\n", what);
}

// HANDLE BeginUpdateResource{A,W}(LPCTSTR pFileName, BOOL bDeleteExistingResources) -- 8.
void begin_update_resource(Marshaler& m, Kernel32ExtManager& mgr, bool wide) {
    const GuestAddr name_ptr = m.arg_ptr(0);
    const bool delete_existing = m.arg32(1) != 0;
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    if (name_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    auto name = wide ? m.read_wide_string(name_ptr, 32768) : m.read_ansi_string(name_ptr, 32768);
    if (name.is_err()) return fail(error_codes::ERROR_NOACCESS);
    const std::string path = wide ? name.value() : capsule::ansi_to_utf8(name.value());
    if (path.empty()) return fail(error_codes::ERROR_INVALID_PARAMETER);

    capsule::Vfs& vfs = mgr.vfs();
    auto info = vfs.stat(path);
    if (info.is_err()) return fail(vfs_error_code(info.error()));
    if ((info.value().attributes & capsule::FileAttributes::ReadOnly) == capsule::FileAttributes::ReadOnly) {
        return fail(error_codes::ERROR_WRITE_PROTECT);
    }
    auto file = vfs.open(path, capsule::AccessMode::ReadWrite, capsule::ShareMode::ReadWrite,
                         capsule::CreationDisposition::OpenExisting);
    if (file.is_err()) return fail(vfs_error_code(file.error()));
    std::vector<u8> bytes;
    for (;;) {
        u8 chunk[65536];
        auto n = vfs.read(file.value(), std::span<u8>(chunk, sizeof(chunk)));
        if (n.is_err()) {
            (void)vfs.close(file.value());
            return fail(vfs_error_code(n.error()));
        }
        if (n.value() == 0) break;
        bytes.insert(bytes.end(), chunk, chunk + n.value());
    }
    (void)vfs.close(file.value());

    ur::OpenError open_error{};
    auto image = ur::open_image(std::move(bytes), delete_existing, &open_error);
    if (!image) return fail(static_cast<u32>(open_error));

    GlobalLocalManager* gl = mgr.global_local_manager();
    const GuestAddr handle =
        gl != nullptr ? static_cast<GuestAddr>(gl->global_alloc(GMEM_FIXED | GMEM_ZEROINIT, 16, /*local=*/true)) : 0;
    if (handle == 0) return fail(error_codes::ERROR_NOT_ENOUGH_MEMORY);
    UpdateSession session;
    session.path = path;
    session.tree = image->resources;
    session.image = std::move(*image);
    {
        std::lock_guard<std::mutex> lock(g_update_mutex);
        g_update_sessions[handle] = std::move(session);
    }
    set_last_error(0);
    m.set_return(handle);
}

// BOOL UpdateResource{A,W}(HANDLE hUpdate, LPCTSTR lpType, LPCTSTR lpName,
//                          WORD wLanguage, LPVOID lpData, DWORD cb) -- 24.
void update_resource_impl(Marshaler& m, bool wide) {
    const GuestAddr handle = m.arg_ptr(0);
    const GuestAddr type_ptr = m.arg_ptr(1);
    const GuestAddr name_ptr = m.arg_ptr(2);
    const u16 lang = static_cast<u16>(m.arg32(3));
    const GuestAddr data = m.arg_ptr(4);
    const u32 cb = m.arg32(5);
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    std::lock_guard<std::mutex> lock(g_update_mutex);
    auto it = g_update_sessions.find(handle);
    if (it == g_update_sessions.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if ((data == 0) != (cb == 0)) return fail(error_codes::ERROR_INVALID_PARAMETER);
    UpdateSession& session = it->second;
    if (session.spoiled) return fail(ERROR_INTERNAL_ERROR);
    auto type = read_res_id(m, type_ptr, wide);
    auto name = read_res_id(m, name_ptr, wide);
    if (!type || !name) return fail(error_codes::ERROR_NOACCESS);
    if (data == 0) {
        if (!ur::erase(session.tree, *type, *name, lang)) {
            session.spoiled = true;
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
    } else {
        std::vector<u8> bytes(cb);
        if (m.memory().read_bytes(data, bytes.data(), cb).is_err()) return fail(error_codes::ERROR_NOACCESS);
        ur::put(session.tree, *type, *name, lang, std::move(bytes));
    }
    set_last_error(0);
    m.set_return(1);
}

// BOOL EndUpdateResource{A,W}(HANDLE hUpdate, BOOL fDiscard) -- 8.
void end_update_resource(Marshaler& m, Kernel32ExtManager& mgr) {
    const GuestAddr handle = m.arg_ptr(0);
    const bool discard = m.arg32(1) != 0;
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    if (handle == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    UpdateSession session;
    {
        std::lock_guard<std::mutex> lock(g_update_mutex);
        auto it = g_update_sessions.find(handle);
        if (it == g_update_sessions.end()) return fail(error_codes::ERROR_INVALID_HANDLE);
        session = std::move(it->second);
        g_update_sessions.erase(it);
    }
    if (GlobalLocalManager* gl = mgr.global_local_manager()) (void)gl->global_free(handle);
    if (discard) {
        set_last_error(0);
        m.set_return(1);
        return;
    }
    if (session.spoiled) return fail(ERROR_INTERNAL_ERROR);
    auto bytes = ur::write_image(session.image, session.tree);
    if (!bytes) {
        unimplemented_once("resource directory not at its section start, or no room for a section header");
        return fail(ERROR_INVALID_DATA);
    }
    capsule::Vfs& vfs = mgr.vfs();
    auto file = vfs.open(session.path, capsule::AccessMode::ReadWrite, capsule::ShareMode::None,
                         capsule::CreationDisposition::OpenExisting);
    if (file.is_err()) return fail(error_codes::ERROR_OPEN_FAILED);
    const capsule::FileHandle fh = file.value();
    auto done = [&]() -> u32 {
        if (auto t = vfs.truncate(fh, 0); t.is_err()) return vfs_error_code(t.error());
        if (auto s = vfs.seek(fh, 0, capsule::SeekOrigin::Begin); s.is_err()) return vfs_error_code(s.error());
        usize written = 0;
        while (written < bytes->size()) {
            auto w = vfs.write(fh, std::span<const u8>(bytes->data() + written, bytes->size() - written));
            if (w.is_err()) return vfs_error_code(w.error());
            if (w.value() == 0) return error_codes::ERROR_WRITE_FAULT;
            written += w.value();
        }
        return 0;
    }();
    (void)vfs.close(fh);
    if (done != 0) return fail(done);
    set_last_error(0);
    m.set_return(1);
}

void kernel32_BeginUpdateResourceA(Marshaler& m, Kernel32ExtManager& mgr) { begin_update_resource(m, mgr, false); }
void kernel32_BeginUpdateResourceW(Marshaler& m, Kernel32ExtManager& mgr) { begin_update_resource(m, mgr, true); }
void kernel32_UpdateResourceA(Marshaler& m, Kernel32ExtManager&) { update_resource_impl(m, false); }
void kernel32_UpdateResourceW(Marshaler& m, Kernel32ExtManager&) { update_resource_impl(m, true); }
void kernel32_EndUpdateResourceA(Marshaler& m, Kernel32ExtManager& mgr) { end_update_resource(m, mgr); }
void kernel32_EndUpdateResourceW(Marshaler& m, Kernel32ExtManager& mgr) { end_update_resource(m, mgr); }

constexpr ExportRow<Kernel32ExtManager> kUpdateResourceExports[] = {
    row<Kernel32ExtManager, kernel32_BeginUpdateResourceA>("BeginUpdateResourceA", 0, 8),
    row<Kernel32ExtManager, kernel32_BeginUpdateResourceW>("BeginUpdateResourceW", 0, 8),
    row<Kernel32ExtManager, kernel32_UpdateResourceA>("UpdateResourceA", 0, 24),
    row<Kernel32ExtManager, kernel32_UpdateResourceW>("UpdateResourceW", 0, 24),
    row<Kernel32ExtManager, kernel32_EndUpdateResourceA>("EndUpdateResourceA", 0, 8),
    row<Kernel32ExtManager, kernel32_EndUpdateResourceW>("EndUpdateResourceW", 0, 8),
};

}  // namespace

void append_update_resource_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kUpdateResourceExports, mgr);
}

}  // namespace vitreo::winapi::kernel32
