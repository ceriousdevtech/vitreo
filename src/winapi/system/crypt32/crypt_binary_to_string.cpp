// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/crypt32/crypt_binary_to_string.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/crypt32/crypt32.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <array>
#include <cstdio>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kFormatMask = 0x0000000Fu;
constexpr u32 kHashData = 0x10000000u;   // CRYPT_STRING_HASHDATA (wincrypt.h)
constexpr u32 kNoCrLf = 0x40000000u;     // CRYPT_STRING_NOCRLF
constexpr u32 kNoCr = 0x80000000u;       // CRYPT_STRING_NOCR
// CRYPT_STRING_STRICT (0x20000000) is a decoding flag; encoding refuses it,
// with every other bit ("flags=20000001", "flags=00000101").
constexpr u32 kValidFlags = kFormatMask | kHashData | kNoCrLf | kNoCr;

constexpr usize kBase64LineChars = 64;
constexpr usize kHexLineBytes = 16;

/// Base64 in lines of 64 characters, each followed by @p new_line.
/// "flags=00000001 size=48" (one full line) and "size=49".
std::string base64(std::span<const u8> data, std::string_view new_line, bool no_lines,
                   bool uri) {
    static constexpr char kStandard[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char kUri[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* table = uri ? kUri : kStandard;
    std::string text;
    for (usize i = 0; i < data.size(); i += 3) {
        const usize left = data.size() - i;
        const u32 v = (u32{data[i]} << 16) | (left > 1 ? u32{data[i + 1]} << 8 : 0u) |
                      (left > 2 ? u32{data[i + 2]} : 0u);
        text.push_back(table[(v >> 18) & 0x3F]);
        text.push_back(table[(v >> 12) & 0x3F]);
        // RFC 4648 section 5 text carries no padding ("flags=0000000d").
        if (left > 1) text.push_back(table[(v >> 6) & 0x3F]);
        else if (!uri) text.push_back('=');
        if (left > 2) text.push_back(table[v & 0x3F]);
        else if (!uri) text.push_back('=');
    }
    if (no_lines) return text;
    std::string out;
    for (usize i = 0; i < text.size(); i += kBase64LineChars) {
        out.append(text, i, kBase64LineChars);
        out.append(new_line);
    }
    return out;
}

void append_hex_byte(std::string& out, u8 byte) {
    static constexpr char kDigits[] = "0123456789abcdef";
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0xF]);
}

/// The hex dump formats: sixteen bytes to a line, a second space after the
/// eighth, optionally an offset column before and an ASCII column after.
std::string hex_dump(std::span<const u8> data, std::string_view new_line, bool no_lines,
                     bool address, bool ascii) {
    std::string out;
    // Plain hex with no new lines is one run of bytes a space apart
    // ("flags=40000004"); the other dump formats keep their line layout and
    // only drop the new line ("flags=4000000a", "flags=40000005").
    if (no_lines && !address && !ascii) {
        for (usize i = 0; i < data.size(); ++i) {
            if (i != 0) out.push_back(' ');
            append_hex_byte(out, data[i]);
        }
        return out;
    }
    constexpr usize kHexColumns = kHexLineBytes * 3;  // a full line's hex text
    for (usize line = 0; line < data.size(); line += kHexLineBytes) {
        const usize count = std::min(kHexLineBytes, data.size() - line);
        if (address) {
            char offset[16];
            std::snprintf(offset, sizeof(offset), "%04zx\t", line);
            out.append(offset);
        }
        const usize hex_start = out.size();
        for (usize i = 0; i < count; ++i) {
            if (i != 0) out.push_back(' ');
            if (i == kHexLineBytes / 2) out.push_back(' ');
            append_hex_byte(out, data[line + i]);
        }
        if (ascii) {
            // The ASCII column starts three spaces past a full line's hex.
            out.append(kHexColumns - (out.size() - hex_start) + 3, ' ');
            for (usize i = 0; i < count; ++i) {
                const u8 c = data[line + i];
                out.push_back(c >= 0x20 && c < 0x7F ? static_cast<char>(c) : '.');
            }
        }
        if (!no_lines) out.append(new_line);
    }
    return out;
}

}  // namespace

std::optional<std::string> format_crypt_binary(std::span<const u8> data, u32 flags) {
    if ((flags & ~kValidFlags) != 0) return std::nullopt;
    const bool no_lines = (flags & kNoCrLf) != 0;
    const std::string_view new_line = (flags & kNoCr) != 0 ? "\n" : "\r\n";

    // CRYPT_STRING_HASHDATA encodes the SHA-1 of the data ("flags=10000001").
    std::array<u8, CC_SHA1_DIGEST_LENGTH> digest{};
    if ((flags & kHashData) != 0) {
        CC_SHA1(data.data(), static_cast<CC_LONG>(data.size()), digest.data());
        data = digest;
    }
    const auto with_header = [&](std::string_view label) {
        std::string out = "-----BEGIN ";
        out.append(label).append("-----");
        if (!no_lines) out.append(new_line);
        out.append(base64(data, new_line, no_lines, /*uri=*/false));
        out.append("-----END ").append(label).append("-----");
        if (!no_lines) out.append(new_line);
        return out;
    };
    switch (flags & kFormatMask) {
    case 0x0: return with_header("CERTIFICATE");               // BASE64HEADER
    case 0x3: return with_header("NEW CERTIFICATE REQUEST");   // BASE64REQUESTHEADER
    case 0x9: return with_header("X509 CRL");                  // BASE64X509CRLHEADER
    case 0x1:                                                  // BASE64
    case 0x6:                                                  // BASE64_ANY
    case 0x7:                                                  // ANY
        return base64(data, new_line, no_lines, /*uri=*/false);
    case 0xD:                                                  // BASE64URI
        return base64(data, new_line, no_lines, /*uri=*/true);
    case kCryptStringBinary:
        return std::string(data.begin(), data.end());
    case 0x4:                                                  // HEX
    case 0x8:                                                  // HEX_ANY
        return hex_dump(data, new_line, no_lines, false, false);
    case 0x5: return hex_dump(data, new_line, no_lines, false, true);   // HEXASCII
    case 0xA: return hex_dump(data, new_line, no_lines, true, false);   // HEXADDR
    case 0xB: return hex_dump(data, new_line, no_lines, true, true);    // HEXASCIIADDR
    case 0xC: {                                                // HEXRAW
        std::string out;
        for (const u8 byte : data) append_hex_byte(out, byte);
        if (!no_lines) out.append(new_line);
        return out;
    }
    default:
        return std::nullopt;                                   // 0xE, 0xF
    }
}

namespace {

// BOOL CryptBinaryToString(const BYTE* pbBinary, DWORD cbBinary, DWORD dwFlags,
//                          LPTSTR pszString, DWORD* pcchString)
u32 crypt_binary_to_string(Marshaler& m, bool wide) {
    const GuestAddr binary = m.arg_ptr(0);
    const u32 size = static_cast<u32>(m.arg(1));
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr out = m.arg_ptr(3);
    const GuestAddr count_ptr = m.arg_ptr(4);
    const auto fail = [](u32 error) {
        set_last_error(error);
        return 0u;
    };
    // "null_binary", "null_count", and every "size=0" line: nothing to
    // encode is ERROR_INVALID_PARAMETER with *pcchString left alone.
    if (binary == 0 || size == 0 || count_ptr == 0) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    std::vector<u8> data(size);
    if (m.memory().read_bytes(binary, data.data(), size).is_err()) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    const auto text = crypt32::format_crypt_binary(data, flags);
    if (!text) {
        // Flags that name no format clear the count ("flags=0000000e").
        (void)m.write_u32(count_ptr, 0);
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    // CRYPT_STRING_BINARY copies the bytes and writes no terminator, in the
    // wide variant too ("flags=00000002", "W units=").
    const bool binary_format = (flags & 0xF) == crypt32::kCryptStringBinary;
    const u32 length = static_cast<u32>(text->size());
    const u32 needed = binary_format ? length : length + 1;
    if (out == 0) {
        (void)m.write_u32(count_ptr, needed);
        return 1;
    }
    const u32 capacity = m.read_u32(count_ptr).value_or(0);
    const auto put = [&](u32 index, u8 value) {
        if (wide && !binary_format) {
            (void)m.write_u16(out + GuestAddr{index} * 2, value);
        } else {
            (void)m.write_u8(out + index, value);
        }
    };
    if (capacity < needed) {
        // "bufferA / bufferW": the narrow variant fills what fits and the
        // wide one writes nothing; the count becomes the required size only
        // when the text fits and its terminator does not. A wide buffer of
        // no characters is an invalid parameter.
        if (wide && capacity == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        if (!wide) {
            for (u32 i = 0; i < capacity && i < length; ++i) {
                put(i, static_cast<u8>((*text)[i]));
            }
        }
        if (capacity >= length) (void)m.write_u32(count_ptr, needed);
        return fail(error_codes::ERROR_MORE_DATA);
    }
    for (u32 i = 0; i < length; ++i) put(i, static_cast<u8>((*text)[i]));
    if (!binary_format) put(length, 0);
    (void)m.write_u32(count_ptr, length);
    return 1;
}

}  // namespace

u32 Crypt32Manager::crypt_binary_to_string_a(Marshaler& m) {
    return crypt_binary_to_string(m, /*wide=*/false);
}

u32 Crypt32Manager::crypt_binary_to_string_w(Marshaler& m) {
    return crypt_binary_to_string(m, /*wide=*/true);
}

}  // namespace vitreo::winapi::crypt32
