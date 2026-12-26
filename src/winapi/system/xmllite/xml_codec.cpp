// SPDX-License-Identifier: LGPL-2.1-only
/// @file xml_codec.cpp
/// @brief XmlLite's native encodings (measured; see xml_codec.hpp).

#include "winapi/system/xmllite/xml_codec.hpp"

#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <array>
#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::xmllite {

namespace {

char16_t lower(char16_t c) { return (c >= 'A' && c <= 'Z') ? static_cast<char16_t>(c + 32) : c; }

struct NameRow {
    const char16_t* name;
    u32 cp;
};

constexpr NameRow kNames[] = {
    {u"utf-8", kCpUtf8},          {u"utf-16", kCpUtf16},        {u"ucs-2", kCpUtf16},
    {u"iso-10646-ucs-2", kCpUtf16}, {u"ucs-4", kCpUcs4},        {u"iso-10646-ucs-4", kCpUcs4},
    {u"us-ascii", kCpAscii},      {u"windows-1250", 1250},      {u"windows-1251", 1251},
    {u"windows-1252", 1252},      {u"windows-1253", 1253},      {u"windows-1254", 1254},
    {u"windows-1255", 1255},      {u"windows-1256", 1256},      {u"windows-1257", 1257},
    {u"windows-1258", 1258},      {u"iso-8859-1", 28591},       {u"iso-8859-2", 28592},
    {u"iso-8859-3", 28593},       {u"iso-8859-4", 28594},       {u"iso-8859-5", 28595},
    {u"iso-8859-6", 28596},       {u"iso-8859-7", 28597},       {u"iso-8859-8", 28598},
    {u"iso-8859-9", 28599},
};

bool is_table_cp(u32 cp) { return (cp >= 1250 && cp <= 1258) || (cp >= 28591 && cp <= 28599); }

struct Table {
    std::array<char16_t, 256> decode{};
    std::unordered_map<char16_t, u8> encode;
};

const Table& table_for(u32 cp) {
    static std::mutex mutex;
    static std::unordered_map<u32, Table*> tables;
    std::lock_guard lock(mutex);
    auto it = tables.find(cp);
    if (it != tables.end()) return *it->second;
    auto* t = new Table();
    for (u32 b = 0; b < 256; ++b) {
        const u8 byte = static_cast<u8>(b);
        u16 out = 0;
        const auto r = codepage::multi_byte_to_wide(cp, 0, &byte, 1, &out, 1);
        t->decode[b] = r.ok() && r.count == 1 ? static_cast<char16_t>(out) : static_cast<char16_t>(b);
    }
    // The exact (non best-fit) encode is the inverse of the decode.
    for (u32 b = 0; b < 256; ++b) t->encode.emplace(t->decode[b], static_cast<u8>(b));
    tables.emplace(cp, t);
    return *t;
}

} // namespace

std::optional<u32> codepage_for_name(std::u16string_view name) {
    // The writer does not take iso-10646-ucs-4 (ENC write iso-10646-ucs-4).
    if (ascii_iequal(name, u"iso-10646-ucs-4")) return std::nullopt;
    for (const NameRow& row : kNames) {
        if (ascii_iequal(name, row.name)) return row.cp;
    }
    return std::nullopt;
}

std::optional<u32> reader_codepage_for_name(std::u16string_view name) {
    // Names the reader knows as multi-byte encodings: in an 8-bit document
    // they fail with MX_E_ENCODINGSWITCH, not MX_E_ENCODINGSIGNATURE
    // (ENC read UTF-16LE, utf-16be, unicode, utf-32, utf-32le).
    static constexpr NameRow kReaderOnly[] = {
        {u"utf-16le", kCpUtf16}, {u"utf-16be", kCpUtf16Be}, {u"unicode", kCpUtf16},
        {u"utf-32", kCpUcs4},    {u"utf-32le", kCpUcs4},
    };
    for (const NameRow& row : kNames)
        if (ascii_iequal(name, row.name)) return row.cp;
    for (const NameRow& row : kReaderOnly)
        if (ascii_iequal(name, row.name)) return row.cp;
    return std::nullopt;
}

bool writer_supports_codepage(u32 cp) {
    return cp == kCpUtf8 || cp == kCpUtf16 || cp == kCpUcs4 || cp == kCpAscii || is_table_cp(cp);
}

bool reader_supports_codepage(u32 cp) {
    return cp == 0 || cp == kCpUcs4Be || writer_supports_codepage(cp);
}

bool is_single_byte(u32 cp) { return cp == kCpAscii || is_table_cp(cp); }

std::u16string declared_name_for_codepage(u32 cp) {
    switch (cp) {
        case kCpUtf8: return u"UTF-8";
        case kCpUtf16: return u"UTF-16";
        case kCpUcs4: return u"UCS-4";
        case kCpAscii: return u"us-ascii";
        default: break;
    }
    std::u16string digits;
    for (char c : std::to_string(cp >= 28591 ? cp - 28590 : cp)) digits.push_back(static_cast<char16_t>(c));
    if (cp >= 1250 && cp <= 1258) return u"WINDOWS-" + digits;
    return u"iso-8859-" + digits;
}

std::optional<char16_t> decode_single_byte(u32 cp, u8 byte) {
    if (cp == kCpAscii) {
        if (byte > 0x7F) return std::nullopt;
        return static_cast<char16_t>(byte);
    }
    return table_for(cp).decode[byte];
}

std::optional<u8> encode_single_byte(u32 cp, char16_t ch) {
    if (cp == kCpAscii) {
        if (ch > 0x7F) return std::nullopt;
        return static_cast<u8>(ch);
    }
    const Table& t = table_for(cp);
    auto it = t.encode.find(ch);
    if (it == t.encode.end()) return std::nullopt;
    return it->second;
}

bool is_name(std::u16string_view s, bool nc) {
    if (s.empty()) return false;
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        if (nc && c == ':') return false;
        if (i == 0 ? !is_name_start(c) : !is_name_char(c)) return false;
    }
    return true;
}

bool is_nmtoken(std::u16string_view s) {
    if (s.empty()) return false;
    for (usize i = 0; i < s.size(); ++i) {
        u32 c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        }
        if (!is_name_char(c)) return false;
    }
    return true;
}

bool ascii_iequal(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

} // namespace vitreo::winapi::xmllite
