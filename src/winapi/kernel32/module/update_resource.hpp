#pragma once

/// @file update_resource.hpp
/// @brief The PE resource-section rewrite behind BeginUpdateResource /
///        UpdateResource / EndUpdateResource, as a pure image transform.
///
/// Every layout rule is measured on Windows 11 (tools/oracle_probe/
/// update_resource_probe.c, tests/oracle_data/update_resource_probe{32,64}
/// .expected); update_resource.cpp states them.

#include <vitreo/common.hpp>

#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::update_resource {

/// A resource type or name: an integer ID or a string. Strings handed to
/// UpdateResource are stored with ASCII a-z upper-cased.
struct ResId {
    bool is_name = false;
    u16 id = 0;
    std::u16string name;
};

/// Directory order: named entries first (ordinal UTF-16 comparison of the
/// upper-cased names), then IDs ascending.
struct ResIdLess {
    bool operator()(const ResId& a, const ResId& b) const;
};

using LangMap = std::map<u16, std::vector<u8>>;
using NameMap = std::map<ResId, LangMap, ResIdLess>;
using TypeMap = std::map<ResId, NameMap, ResIdLess>;

/// The image read by BeginUpdateResource.
struct Image {
    std::vector<u8> bytes;
    TypeMap resources;  ///< existing resources (empty when deleted at Begin)
};

/// Why an image cannot be opened for update (Win32 errors).
enum class OpenError : u32 {
    EmptyFile = 1006,     ///< ERROR_FILE_INVALID
    NotAnImage = 193,     ///< ERROR_BAD_EXE_FORMAT
};

/// Parse @p bytes as a PE32 or PE32+ image and, unless @p delete_existing,
/// its resource tree.
[[nodiscard]] std::optional<Image> open_image(std::vector<u8> bytes, bool delete_existing,
                                              OpenError* error);

/// Upper-case ASCII a-z, as UpdateResource stores names.
[[nodiscard]] std::u16string upcase_name(std::u16string_view name);

/// Add or replace (type, name, lang).
void put(TypeMap& tree, const ResId& type, const ResId& name, u16 lang, std::vector<u8> data);
/// Delete (type, name, lang); false when it does not exist.
[[nodiscard]] bool erase(TypeMap& tree, const ResId& type, const ResId& name, u16 lang);

/// The bytes EndUpdateResource writes, or nullopt when the image has no
/// room for a new section header.
[[nodiscard]] std::optional<std::vector<u8>> write_image(const Image& image, const TypeMap& tree);

}  // namespace vitreo::winapi::update_resource
