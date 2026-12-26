// SPDX-License-Identifier: LGPL-2.1-only

/// @file ldr_resource.cpp
/// @brief LdrFindResource_U, LdrFindResourceDirectory_U, LdrAccessResource.
///
/// Every status and every language choice below is a line of
/// tools/oracle_probe/ldr_resource_probe.expected. The directory layout is
/// winnt.h IMAGE_RESOURCE_DIRECTORY / _ENTRY / _DIR_STRING_U / _DATA_ENTRY.

#include "winapi/system/ntdll/ldr_resource.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "core/memory/guest_memory.hpp"

#include <array>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline ntdll::ldr {

namespace {

// The UI language every Vitreo locale query reports
// (LocaleStringManager::get_user_default_ui_language and
// get_system_default_ui_language): en-US.
constexpr u16 kUiLanguage = 0x0409;

struct ImageHeaders {
    u32 resource_rva = 0;
    u32 resource_size = 0;
    u32 size_of_image = 0;
};

/// winnt.h IMAGE_DOS_HEADER / IMAGE_NT_HEADERS as mapped at @p base:
/// IMAGE_DIRECTORY_ENTRY_RESOURCE (2) and SizeOfImage (optional header +0x38
/// in PE32 and PE32+).
std::optional<ImageHeaders> mapped_headers(GuestMemory& memory, GuestAddr base) {
    if (memory.read_u16(base).value_or(0) != 0x5A4Du) return std::nullopt;
    const u32 nt = memory.read_u32(base + 0x3Cu).value_or(0);
    if (nt == 0 || nt > 0x10000000u ||
        memory.read_u32(base + nt).value_or(0) != 0x00004550u) {
        return std::nullopt;
    }
    const GuestAddr optional = base + nt + 0x18u;
    const u16 magic = memory.read_u16(optional).value_or(0);
    // Offset of the data directories in the optional header: PE32 0x60,
    // PE32+ 0x70; NumberOfRvaAndSizes sits four bytes before them.
    const u32 directories = magic == 0x10Bu ? 0x60u : magic == 0x20Bu ? 0x70u : 0u;
    if (directories == 0) return std::nullopt;
    ImageHeaders headers;
    headers.size_of_image = memory.read_u32(optional + 0x38u).value_or(0);
    if (memory.read_u32(optional + directories - 4u).value_or(0) > 2u) {
        headers.resource_rva = memory.read_u32(optional + directories + 2u * 8u).value_or(0);
        headers.resource_size =
            memory.read_u32(optional + directories + 2u * 8u + 4u).value_or(0);
    }
    return headers;
}

struct DirectoryEntry {
    u32 name = 0;     ///< id, or 0x80000000 | offset of the name string
    u32 target = 0;   ///< 0x80000000 | offset of a subdirectory, or of a data entry
};

std::vector<DirectoryEntry> directory_entries(GuestMemory& memory, GuestAddr directory) {
    const u32 named = memory.read_u16(directory + 12u).value_or(0);
    const u32 ids = memory.read_u16(directory + 14u).value_or(0);
    std::vector<DirectoryEntry> entries;
    entries.reserve(named + ids);
    for (u32 i = 0; i < named + ids; ++i) {
        const GuestAddr at = directory + 16u + i * 8u;
        entries.push_back({memory.read_u32(at).value_or(0),
                           memory.read_u32(at + 4u).value_or(0)});
    }
    return entries;
}

/// The entry of @p directory keyed by @p key. A name must equal the stored
/// name unit for unit ("rcdata/named_item(lower)", "rcdata/NAMED(prefix)":
/// no case folding, no prefix match at this layer).
std::optional<DirectoryEntry> find_entry(GuestMemory& memory, const ResourceSection& section,
                                         GuestAddr directory, const ResourceKey& key) {
    for (const DirectoryEntry& entry : directory_entries(memory, directory)) {
        const bool named = (entry.name & 0x80000000u) != 0;
        if (!key.named) {
            if (!named && entry.name == key.id) return entry;
            continue;
        }
        if (!named) continue;
        const GuestAddr stored = section.root + (entry.name & 0x7FFFFFFFu);
        const u32 length = memory.read_u16(stored).value_or(0);
        if (length != key.name.size()) continue;
        bool equal = true;
        for (u32 i = 0; i < length && equal; ++i) {
            equal = static_cast<u16>(key.name[i]) ==
                    memory.read_u16(stored + 2u + i * 2u).value_or(0);
        }
        if (equal) return entry;
    }
    return std::nullopt;
}

/// The language entry a level-3 lookup settles on.
///  - A specific language: itself, its primary language with the neutral
///    sublanguage, then the language-neutral entry -- and nothing else
///    ("rcdata/5/en-GB", "rcdata/6/fr-FR", "rcdata/3/en-US(fr only)").
///  - 0 (neutral): the neutral entry first, then as for the defaults.
///  - 0x0400 / 0x0800 (user / system default): the UI language, its primary
///    language, the neutral entry, then the first entry of the directory
///    ("rcdata/6/0400", "rcdata/2/0400", "rcdata/4/0400(de,en-GB)").
std::optional<DirectoryEntry> find_language(GuestMemory& memory, GuestAddr directory,
                                            u64 language) {
    const auto entries = directory_entries(memory, directory);
    const auto with_id = [&](u32 id) -> std::optional<DirectoryEntry> {
        for (const DirectoryEntry& entry : entries) {
            if ((entry.name & 0x80000000u) == 0 && entry.name == id) return entry;
        }
        return std::nullopt;
    };
    if (language > 0xFFFFu) return std::nullopt;
    const u16 langid = static_cast<u16>(language);
    const bool defaults = langid == 0 || langid == 0x0400u || langid == 0x0800u;
    std::array<u32, 3> candidates{};
    if (!defaults) {
        candidates = {langid, static_cast<u32>(langid & 0x03FFu), 0u};
    } else if (langid == 0) {
        candidates = {0u, kUiLanguage, kUiLanguage & 0x03FFu};
    } else {
        candidates = {kUiLanguage, kUiLanguage & 0x03FFu, 0u};
    }
    for (u32 id : candidates) {
        if (auto entry = with_id(id)) return entry;
    }
    if (defaults && !entries.empty()) return entries.front();
    return std::nullopt;
}

}  // namespace

std::optional<ResourceSection> resource_section(GuestMemory& memory,
                                                const ModuleManager* modules,
                                                u64 handle) {
    if (handle == 0) return std::nullopt;
    const GuestAddr untagged = static_cast<GuestAddr>(handle) & ~static_cast<GuestAddr>(3u);
    const auto headers = mapped_headers(memory, untagged);
    const auto end_of = [&](GuestAddr base, GuestAddr root, u32 size) {
        return headers && headers->size_of_image != 0 ? base + headers->size_of_image
                                                      : root + size;
    };
    // An image: its own headers, as they are now.
    if ((handle & 3u) == 0 && headers) {
        if (headers->resource_rva == 0) return std::nullopt;
        const GuestAddr root = untagged + headers->resource_rva;
        return ResourceSection{untagged, root, headers->resource_size,
                               end_of(untagged, root, headers->resource_size)};
    }
    // A LoadLibraryEx datafile / image-resource mapping, or a module whose
    // headers are not mapped: the loader's record of its directory.
    u32 rva = 0;
    u32 size = 0;
    GuestAddr base = 0;
    if (modules != nullptr &&
        modules->resource_directory_for_base(static_cast<GuestAddr>(handle), rva, size,
                                             &base) &&
        rva != 0) {
        return ResourceSection{base, base + rva, size, end_of(base, base + rva, size)};
    }
    return std::nullopt;
}

u32 find_data_entry(GuestMemory& memory, const ResourceSection& section,
                    const ResourceKey& type, const ResourceKey& name, u64 language,
                    GuestAddr& entry_out) {
    const auto by_type = find_entry(memory, section, section.root, type);
    if (!by_type) return kStatusResourceTypeNotFound;
    if ((by_type->target & 0x80000000u) == 0) return kStatusResourceDataNotFound;
    const GuestAddr names = section.root + (by_type->target & 0x7FFFFFFFu);
    const auto by_name = find_entry(memory, section, names, name);
    if (!by_name) return kStatusResourceNameNotFound;
    if ((by_name->target & 0x80000000u) == 0) return kStatusResourceDataNotFound;
    const GuestAddr languages = section.root + (by_name->target & 0x7FFFFFFFu);
    const auto by_language = find_language(memory, languages, language);
    if (!by_language) return kStatusResourceLangNotFound;
    if ((by_language->target & 0x80000000u) != 0) return kStatusResourceDataNotFound;
    entry_out = section.root + by_language->target;
    return kStatusSuccess;
}

u32 walk_directories(GuestMemory& memory, const ResourceSection& section,
                     const ResourceKey* keys, u32 levels, GuestAddr& found_out,
                     bool& is_directory_out) {
    static constexpr u32 kMissing[] = {kStatusResourceTypeNotFound,
                                       kStatusResourceNameNotFound};
    GuestAddr directory = section.root;
    found_out = directory;
    is_directory_out = true;
    for (u32 depth = 0; depth < levels && depth < 2; ++depth) {
        const auto entry = find_entry(memory, section, directory, keys[depth]);
        if (!entry) return kMissing[depth];
        found_out = section.root + (entry->target & 0x7FFFFFFFu);
        is_directory_out = (entry->target & 0x80000000u) != 0;
        if (!is_directory_out) break;
        directory = found_out;
    }
    return kStatusSuccess;
}

u32 access_resource(GuestMemory& memory, const ResourceSection& section, GuestAddr entry,
                    GuestAddr& data_out, u32& size_out) {
    // IMAGE_RESOURCE_DATA_ENTRY (16 bytes): OffsetToData (an RVA) +0, Size +4.
    if (entry < section.base || entry + 16u > section.image_end) {
        return kStatusInvalidImageFormat;
    }
    data_out = section.base + memory.read_u32(entry).value_or(0);
    size_out = memory.read_u32(entry + 4u).value_or(0);
    return kStatusSuccess;
}

}  // namespace vitreo::winapi::ntdll::ldr

namespace vitreo::winapi::inline ntdll {

namespace {

constexpr u32 kSuccess = ldr::kStatusSuccess;
constexpr u32 kInvalidParameter = 0xC000000Du;
constexpr u32 kResourceDataNotFound = ldr::kStatusResourceDataNotFound;
constexpr u32 kInvalidParameter3 = 0xC00000F1u;
constexpr u32 kResourceLangNotFound = ldr::kStatusResourceLangNotFound;

/// LDR_RESOURCE_INFO member @p depth: an id up to 0xFFFF, else a pointer to
/// a NUL-terminated UTF-16 name.
ldr::ResourceKey read_key(Marshaler& m, GuestAddr info, u32 depth) {
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    const u64 value = m.read_ptr(info + depth * ptr).value_or(0);
    ldr::ResourceKey key;
    if (value <= 0xFFFFu) {
        key.id = static_cast<u16>(value);
        return key;
    }
    key.named = true;
    for (u32 i = 0; i < 0x8000u; ++i) {
        const u16 unit = m.memory().read_u16(static_cast<GuestAddr>(value) + i * 2u).value_or(0);
        if (unit == 0) break;
        key.name.push_back(static_cast<char16_t>(unit));
    }
    return key;
}

}  // namespace

// NTSTATUS LdrFindResource_U(PVOID DllHandle, const LDR_RESOURCE_INFO* Info,
//     ULONG Level, PIMAGE_RESOURCE_DATA_ENTRY* ResourceDataEntry)
void impl_LdrFindResource_U(Marshaler& m, NtdllExtManager& mgr) {
    const auto section = ldr::resource_section(m.memory(), mgr.module_manager(), m.arg(0));
    if (!section) {
        m.set_return(kResourceDataNotFound);
        return;
    }
    // "find rcdata/1 as level": only a full type/name/language path names a
    // data entry.
    if (static_cast<u32>(m.arg(2)) != 3u) {
        m.set_return(kInvalidParameter3);
        return;
    }
    const GuestAddr info = m.arg_ptr(1);
    const u32 ptr = m.cpu_is_64bit() ? 8u : 4u;
    GuestAddr entry = 0;
    const u32 status = ldr::find_data_entry(m.memory(), *section, read_key(m, info, 0),
                                            read_key(m, info, 1),
                                            m.read_ptr(info + 2u * ptr).value_or(0), entry);
    if (status != kSuccess) {
        m.set_return(status);
        return;
    }
    (void)m.write_ptr(m.arg_ptr(3), entry);
    m.set_return(kSuccess);
}

// NTSTATUS LdrFindResourceDirectory_U(PVOID DllHandle,
//     const LDR_RESOURCE_INFO* Info, ULONG Level,
//     PIMAGE_RESOURCE_DIRECTORY* ResourceDirectory)
void impl_LdrFindResourceDirectory_U(Marshaler& m, NtdllExtManager& mgr) {
    const auto section = ldr::resource_section(m.memory(), mgr.module_manager(), m.arg(0));
    if (!section) {
        m.set_return(kResourceDataNotFound);
        return;
    }
    const u32 level = static_cast<u32>(m.arg(2));
    if (level > 3u) {
        m.set_return(kInvalidParameter3);  // "dir rcdata/1 level=4"
        return;
    }
    // Level 3 walks the type and the name and then has no directory to give
    // ("dir rcdata/1 level=3", "dir rcdata/1/en-US level=3").
    const ldr::ResourceKey keys[2] = {read_key(m, m.arg_ptr(1), 0),
                                      read_key(m, m.arg_ptr(1), 1)};
    GuestAddr found = 0;
    bool is_directory = false;
    const u32 status = ldr::walk_directories(m.memory(), *section, keys,
                                             level < 3u ? level : 2u, found, is_directory);
    if (status != kSuccess) {
        m.set_return(status);
        return;
    }
    if (level == 3u || !is_directory) {
        m.set_return(kResourceLangNotFound);
        return;
    }
    (void)m.write_ptr(m.arg_ptr(3), found);
    m.set_return(kSuccess);
}

// NTSTATUS LdrAccessResource(PVOID DllHandle,
//     const IMAGE_RESOURCE_DATA_ENTRY* ResourceDataEntry, PVOID* Resource,
//     PULONG Size)
void impl_LdrAccessResource(Marshaler& m, NtdllExtManager& mgr) {
    const u64 handle = m.arg(0);
    if (handle == 0) {
        m.set_return(kInvalidParameter);  // "access null_handle"
        return;
    }
    const auto section = ldr::resource_section(m.memory(), mgr.module_manager(), handle);
    if (!section) {
        m.set_return(kResourceDataNotFound);  // "access not_image"
        return;
    }
    GuestAddr data = 0;
    u32 size = 0;
    const u32 status = ldr::access_resource(m.memory(), *section, m.arg_ptr(1), data, size);
    if (status != kSuccess) {
        m.set_return(status);  // "ldraccess heap"
        return;
    }
    // Both outputs are optional ("access null_data", "null_size", "both_null").
    const GuestAddr data_out = m.arg_ptr(2);
    const GuestAddr size_out = m.arg_ptr(3);
    if (data_out != 0) (void)m.write_ptr(data_out, data);
    if (size_out != 0) (void)m.write_u32(size_out, size);
    m.set_return(kSuccess);
}

}  // namespace vitreo::winapi::ntdll
