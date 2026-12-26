// SPDX-License-Identifier: LGPL-2.1-only
/// @file guid_text.cpp
/// @brief Canonical text form of a Windows GUID.

#include "guid_text.hpp"

#include <algorithm>

namespace vitreo::winapi {

namespace {

template <class Char>
[[nodiscard]] int hex_value(Char c) {
    if (c >= Char('0') && c <= Char('9')) return static_cast<int>(c - Char('0'));
    if (c >= Char('a') && c <= Char('f')) return static_cast<int>(c - Char('a')) + 10;
    if (c >= Char('A') && c <= Char('F')) return static_cast<int>(c - Char('A')) + 10;
    return -1;
}

/// `s` is the 36-character 8-4-4-4-12 form, without braces.
template <class Char>
[[nodiscard]] std::optional<std::array<u8, 16>> parse_plain(std::basic_string_view<Char> s) {
    if (s.size() != 36) return std::nullopt;
    // The 16 bytes in the order the text spells them. Every group holds an
    // even number of digits, so a digit pair never straddles a hyphen.
    std::array<u8, 16> spelled{};
    usize n = 0;
    for (usize i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != Char('-')) return std::nullopt;
            continue;
        }
        const int hi = hex_value(s[i]);
        const int lo = hex_value(s[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        spelled[n++] = static_cast<u8>(hi * 16 + lo);
        ++i;
    }
    // Data1, Data2 and Data3 are spelled most significant byte first and
    // stored little-endian; Data4 is spelled in memory order.
    std::array<u8, 16> guid = spelled;
    guid[0] = spelled[3];
    guid[1] = spelled[2];
    guid[2] = spelled[1];
    guid[3] = spelled[0];
    guid[4] = spelled[5];
    guid[5] = spelled[4];
    guid[6] = spelled[7];
    guid[7] = spelled[6];
    return guid;
}

template <class Char>
[[nodiscard]] std::optional<std::array<u8, 16>> parse_braced(std::basic_string_view<Char> s) {
    if (s.size() != 38 || s.front() != Char('{') || s.back() != Char('}')) return std::nullopt;
    return parse_plain(s.substr(1, 36));
}

template <class Char>
[[nodiscard]] std::optional<std::array<u8, 16>> parse_either(std::basic_string_view<Char> s) {
    return s.size() == 38 ? parse_braced(s) : parse_plain(s);
}

} // namespace

std::string format_guid_text(std::span<const u8, 16> guid, GuidTextForm form) {
    std::array<u8, 16> bytes;
    std::copy(guid.begin(), guid.end(), bytes.begin());
    return format_guid_text(guid_from_le_bytes(bytes), form);
}

std::string format_guid_braced(const std::array<u8, 16>& guid) {
    return format_guid_text(guid, GuidTextForm::BracedUpper);
}

std::optional<std::array<u8, 16>> parse_guid_braced(std::string_view text) {
    return parse_braced(text);
}

std::optional<std::array<u8, 16>> parse_guid_plain(std::string_view text) {
    return parse_plain(text);
}

std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::string_view text) {
    return parse_either(text);
}

std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::u16string_view text) {
    return parse_either(text);
}

std::optional<std::array<u8, 16>> parse_guid_braced_or_plain(std::wstring_view text) {
    return parse_either(text);
}

} // namespace vitreo::winapi
