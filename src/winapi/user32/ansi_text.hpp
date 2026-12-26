#pragma once

/// @file ansi_text.hpp
/// @brief CP_ACP <-> UTF-16 for the user32 *A entry points, through the
/// measured MultiByteToWideChar / WideCharToMultiByte tables.

#include <vitreo/common.hpp>
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::ansi_text {

/// One wchar_t per UTF-16 unit.
inline std::wstring to_wide(const std::string& ansi) {
    if (ansi.empty()) return {};
    std::vector<u16> buf(ansi.size() * 2 + 4, 0);
    const auto r = codepage::multi_byte_to_wide(
        codepage::kCpAcp, 0, reinterpret_cast<const u8*>(ansi.data()), ansi.size(),
        buf.data(), buf.size());
    std::wstring out;
    out.reserve(r.count);
    for (u32 i = 0; i < r.count; ++i) out.push_back(static_cast<wchar_t>(buf[i]));
    return out;
}

inline std::string to_ansi(const std::wstring& wide) {
    if (wide.empty()) return {};
    std::vector<u16> src;
    src.reserve(wide.size());
    for (wchar_t c : wide) src.push_back(static_cast<u16>(c));
    std::vector<u8> buf(wide.size() * 4 + 4, 0);
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, 0, src.data(), src.size(),
                                                buf.data(), buf.size(), nullptr, false);
    return std::string(reinterpret_cast<const char*>(buf.data()), r.count);
}

// Window and control text is held one code point per wchar_t: the Cocoa bridge
// reads it as UTF-32 (to_nsstring), so a surrogate pair must be joined first.

inline std::wstring text_from_utf16(std::u16string_view units) {
    std::wstring out;
    out.reserve(units.size());
    for (usize i = 0; i < units.size(); ++i) {
        const u32 hi = units[i];
        if (hi >= 0xD800 && hi <= 0xDBFF && i + 1 < units.size() &&
            units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
            const u32 lo = units[++i];
            out.push_back(static_cast<wchar_t>(0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u)));
        } else {
            out.push_back(static_cast<wchar_t>(hi));
        }
    }
    return out;
}

inline std::u16string text_to_utf16(const std::wstring& text) {
    std::u16string out;
    out.reserve(text.size());
    for (wchar_t c : text) {
        const auto cp = static_cast<u32>(c);
        if (cp >= 0x10000 && cp <= 0x10FFFF) {
            out.push_back(static_cast<char16_t>(0xD800u + ((cp - 0x10000u) >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + ((cp - 0x10000u) & 0x3FFu)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

/// *A input: guest bytes in the process ANSI code page.
inline std::wstring text_from_acp(std::string_view ansi) {
    return text_from_utf16(acp_to_utf16(ansi));
}

/// *W input as returned by Marshaler::read_wide_string.
inline std::wstring text_from_utf8(std::string_view utf8) {
    return text_from_utf16(utf8_to_utf16_lossy(utf8));
}

/// *A output.
inline std::string text_to_acp(const std::wstring& text) {
    return utf16_to_acp(text_to_utf16(text));
}

} // namespace vitreo::winapi::ansi_text
