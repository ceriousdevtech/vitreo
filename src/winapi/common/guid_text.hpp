// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file guid_text.hpp
/// @brief Canonical text form of a Windows GUID.
///
/// Registry keys under HKCR\CLSID, HKCR\Interface and HKCR\TypeLib are named
/// by the braced, upper-case, hyphenated form of a GUID. More than one DLL
/// implementation needs to produce those key names, and they have to agree
/// exactly -- a single stray case or brace makes a key the guest writes and a
/// key the guest reads two different keys.

#include <vitreo/common.hpp>
#include <vitreo/guid_text.hpp>

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vitreo::winapi {

/// Byte-wise equality of two GUIDs held as their 16 bytes in memory order.
[[nodiscard]] inline bool guid_equal(const std::array<u8, 16>& left,
                                     const std::array<u8, 16>& right) noexcept {
    return left == right;
}

/// Format the 16 bytes of a GUID as `{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}`.
///
/// @param guid GUID bytes in memory order: Data1, Data2 and Data3 are stored
///             little-endian, Data4 is a plain byte string.
[[nodiscard]] std::string format_guid_braced(const std::array<u8, 16>& guid);

using ::vitreo::GuidTextForm;
using ::vitreo::format_guid_text;

/// Format a GUID given as its 16 bytes in memory order.
[[nodiscard]] std::string format_guid_text(std::span<const u8, 16> guid, GuidTextForm form);

/// Parse exactly `{8-4-4-4-12}` (38 characters, both braces, either hex case)
/// into the 16 bytes in memory order. Anything else, including surrounding
/// white space, is std::nullopt.
[[nodiscard]] std::optional<std::array<u8, 16>> parse_guid_braced(std::string_view text);

/// Parse exactly `8-4-4-4-12` (36 characters, no braces, either hex case).
[[nodiscard]] std::optional<std::array<u8, 16>> parse_guid_plain(std::string_view text);

/// Parse either spelling: both braces or none. One brace alone, white space
/// or any other character is std::nullopt.
[[nodiscard]] std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::string_view text);
[[nodiscard]] std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::u16string_view text);
[[nodiscard]] std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::wstring_view text);

} // namespace vitreo::winapi
