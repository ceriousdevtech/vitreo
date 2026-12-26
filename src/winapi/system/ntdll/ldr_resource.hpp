// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ldr_resource.hpp
/// @brief ntdll's loader resource services: LdrFindResource_U,
/// LdrFindResourceDirectory_U and LdrAccessResource, and the resource core
/// kernel32's FindResource / LoadResource / SizeofResource are built on.
///
/// None is on Learn. Contract: tools/oracle_probe/ldr_resource_probe.c and
/// ldr_resource_probe.expected (one recording; x64 and WoW64 are identical),
/// and tests/oracle_data/resource_api_probe{,.x86}.expected for the kernel32
/// layer and the entry-range rule.

#include <vitreo/types.hpp>

#include <optional>
#include <string>
#include "winapi/fwd.hpp"

namespace vitreo {
class GuestMemory;
}

namespace vitreo::winapi::inline ntdll {

class ModuleManager;
class NtdllExtManager;

void impl_LdrFindResource_U(Marshaler& m, NtdllExtManager& mgr);
void impl_LdrFindResourceDirectory_U(Marshaler& m, NtdllExtManager& mgr);
void impl_LdrAccessResource(Marshaler& m, NtdllExtManager& mgr);

namespace ldr {

inline constexpr u32 kStatusSuccess = 0x00000000u;
inline constexpr u32 kStatusInvalidImageFormat = 0xC000007Bu;
inline constexpr u32 kStatusResourceDataNotFound = 0xC0000089u;
inline constexpr u32 kStatusResourceTypeNotFound = 0xC000008Au;
inline constexpr u32 kStatusResourceNameNotFound = 0xC000008Bu;
inline constexpr u32 kStatusResourceLangNotFound = 0xC0000204u;

/// The resource directory of one mapped module.
struct ResourceSection {
    GuestAddr base = 0;       ///< the mapping RVAs are relative to
    GuestAddr root = 0;       ///< the root IMAGE_RESOURCE_DIRECTORY
    u32 size = 0;
    GuestAddr image_end = 0;  ///< end of the mapping (base + SizeOfImage)
};

/// The resource directory of the module @p handle names. An image's own
/// in-memory headers name it, read on every call: a module that rewrites its
/// IMAGE_DIRECTORY_ENTRY_RESOURCE at run time is searched through the new
/// directory ("patched dir: PNH found in copy"). The loader's records serve
/// LoadLibraryEx datafile / image-resource handles and modules without
/// mapped headers. nullopt for anything else ("find not-image").
[[nodiscard]] std::optional<ResourceSection> resource_section(
    GuestMemory& memory, const ModuleManager* modules, u64 handle);

/// One level of a resource path: an integer id, or a name compared unit for
/// unit with the stored IMAGE_RESOURCE_DIR_STRING_U.
struct ResourceKey {
    bool named = false;
    u16 id = 0;
    std::u16string name;
};

/// Walk type / name / language to an IMAGE_RESOURCE_DATA_ENTRY. @p language
/// follows the LdrFindResource_U rules (0 = neutral, 0x0400 / 0x0800 = the
/// defaults, else that language, its primary language, then neutral).
/// Returns an NTSTATUS; @p entry_out receives the data entry's address.
[[nodiscard]] u32 find_data_entry(GuestMemory& memory, const ResourceSection& section,
                                  const ResourceKey& type, const ResourceKey& name,
                                  u64 language, GuestAddr& entry_out);

/// Follow the first @p levels (at most 2) of @p keys from the root, stopping
/// at a data entry. Level 0 is the root itself. Returns an NTSTATUS.
[[nodiscard]] u32 walk_directories(GuestMemory& memory, const ResourceSection& section,
                                   const ResourceKey* keys, u32 levels, GuestAddr& found_out,
                                   bool& is_directory_out);

/// The data a resource data entry names. The entry must lie inside the
/// module's mapping ("ldraccess in-image" succeeds even outside the resource
/// directory; "ldraccess heap" is STATUS_INVALID_IMAGE_FORMAT). Returns an
/// NTSTATUS.
[[nodiscard]] u32 access_resource(GuestMemory& memory, const ResourceSection& section,
                                  GuestAddr entry, GuestAddr& data_out, u32& size_out);

}  // namespace ldr
}  // namespace vitreo::winapi::ntdll
