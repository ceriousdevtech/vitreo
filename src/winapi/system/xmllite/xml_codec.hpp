// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file xml_codec.hpp
/// @brief XmlLite's character encodings and XML character classes.
///
/// The native encoding set was measured on Windows 11 (x86 and x64) with
/// tools/oracle_probe/xmllite_probe.c (`ENC` / `CP` lines of
/// tests/oracle_data/xmllite_probe{32,64}.expected): without an
/// IMultiLanguage2 the reader and writer accept exactly
///   names (case-insensitive): utf-8, utf-16, ucs-2, iso-10646-ucs-2, ucs-4,
///     iso-10646-ucs-4, us-ascii, windows-1250..windows-1258,
///     iso-8859-1..iso-8859-9;
///   code pages: 65001, 1200, 12000, 20127, 1250..1258, 28591..28599 (the
///     reader also 12001 and 0, which means "detect").
/// Every other name or code page fails with MX_E_ENCODING (writer) or
/// MX_E_ENCODINGSIGNATURE (reader). A writer created from a code page
/// declares the names "UTF-8", "UTF-16", "UCS-4", "us-ascii",
/// "WINDOWS-125x" and "iso-8859-x"; one created from a name declares the
/// name as given.

#include <vitreo/common.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace vitreo::winapi::xmllite {

inline constexpr u32 kCpUtf8 = 65001;
inline constexpr u32 kCpUtf16 = 1200;
inline constexpr u32 kCpUtf16Be = 1201;
inline constexpr u32 kCpUcs4 = 12000;
inline constexpr u32 kCpUcs4Be = 12001;
inline constexpr u32 kCpAscii = 20127;

/// The code page XmlLite maps an encoding name to, if it is native.
[[nodiscard]] std::optional<u32> codepage_for_name(std::u16string_view name);
/// The reader's wider name table (adds the multi-byte names it recognizes
/// but cannot switch to from an 8-bit document).
[[nodiscard]] std::optional<u32> reader_codepage_for_name(std::u16string_view name);
/// Whether the writer can produce @p cp.
[[nodiscard]] bool writer_supports_codepage(u32 cp);
/// Whether the reader accepts @p cp from CreateXmlReaderInputWithEncodingCodePage.
[[nodiscard]] bool reader_supports_codepage(u32 cp);
/// The name a writer created from code page @p cp puts in its declaration.
[[nodiscard]] std::u16string declared_name_for_codepage(u32 cp);
/// One byte unit per character (single-byte code pages, us-ascii, UTF-8 is not).
[[nodiscard]] bool is_single_byte(u32 cp);

/// Decode one single-byte character of @p cp; nullopt when the byte has no
/// character (us-ascii bytes above 0x7F).
[[nodiscard]] std::optional<char16_t> decode_single_byte(u32 cp, u8 byte);
/// Encode @p ch (a BMP character) into single-byte @p cp; nullopt when the
/// code page has no exact (non best-fit) mapping.
[[nodiscard]] std::optional<u8> encode_single_byte(u32 cp, char16_t ch);

// XML 1.0 character classes (Fifth Edition, sections 2.2 and 2.3).
[[nodiscard]] constexpr bool is_xml_char(u32 c) noexcept {
    return c == 0x9 || c == 0xA || c == 0xD || (c >= 0x20 && c <= 0xD7FF) ||
           (c >= 0xE000 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0x10FFFF);
}
[[nodiscard]] constexpr bool is_xml_space(u32 c) noexcept {
    return c == 0x20 || c == 0x9 || c == 0xA || c == 0xD;
}
[[nodiscard]] constexpr bool is_name_start(u32 c) noexcept {
    return c == ':' || (c >= 'A' && c <= 'Z') || c == '_' || (c >= 'a' && c <= 'z') ||
           (c >= 0xC0 && c <= 0xD6) || (c >= 0xD8 && c <= 0xF6) || (c >= 0xF8 && c <= 0x2FF) ||
           (c >= 0x370 && c <= 0x37D) || (c >= 0x37F && c <= 0x1FFF) || (c >= 0x200C && c <= 0x200D) ||
           (c >= 0x2070 && c <= 0x218F) || (c >= 0x2C00 && c <= 0x2FEF) || (c >= 0x3001 && c <= 0xD7FF) ||
           (c >= 0xF900 && c <= 0xFDCF) || (c >= 0xFDF0 && c <= 0xFFFD) || (c >= 0x10000 && c <= 0xEFFFF);
}
[[nodiscard]] constexpr bool is_name_char(u32 c) noexcept {
    return is_name_start(c) || c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 0xB7 ||
           (c >= 0x300 && c <= 0x36F) || (c >= 0x203F && c <= 0x2040);
}
[[nodiscard]] constexpr bool is_pubid_char(u32 c) noexcept {
    return c == 0x20 || c == 0xD || c == 0xA || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || (c != 0 && std::u16string_view(u"-'()+,./:=?;!*#@$_%").find(static_cast<char16_t>(c)) !=
                                                    std::u16string_view::npos);
}

/// Whether @p s is a Name (or, with @p nc, an NCName: no colon).
[[nodiscard]] bool is_name(std::u16string_view s, bool nc = false);
[[nodiscard]] bool is_nmtoken(std::u16string_view s);
/// ASCII case-insensitive equality.
[[nodiscard]] bool ascii_iequal(std::u16string_view a, std::u16string_view b);

} // namespace vitreo::winapi::xmllite
