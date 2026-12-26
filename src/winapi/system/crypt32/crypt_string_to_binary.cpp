// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_string_to_binary.cpp
/// @brief CRYPT32.dll CryptStringToBinaryA/W: Base64, PEM-armoured and hex text to bytes.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "x509_parse.hpp"
#include "guest_block.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#endif

namespace vitreo::winapi::inline crypt32 {

// =============================================================================
// CryptStringToBinaryA / CryptBinaryToStringA -- Base64/HEX encode/decode
// =============================================================================
//
// Constants (from wincrypt.h):
//   CRYPT_STRING_BASE64HEADER  = 0x00000000
//   CRYPT_STRING_BASE64        = 0x00000001
//   CRYPT_STRING_BINARY        = 0x00000002
//   CRYPT_STRING_BASE64REQUESTHEADER = 0x00000003
//   CRYPT_STRING_HEX           = 0x00000004
//   CRYPT_STRING_HEXASCII      = 0x00000005
//   CRYPT_STRING_BASE64_ANY    = 0x00000006
//   CRYPT_STRING_ANY           = 0x00000007
//   CRYPT_STRING_HEX_ANY       = 0x00000008
//   CRYPT_STRING_HEXADDR       = 0x0000000a
//   CRYPT_STRING_HEXASCIIADDR  = 0x0000000b
//   CRYPT_STRING_HEXRAW        = 0x0000000c
//   CRYPT_STRING_NOCRLF        = 0x40000000
//   CRYPT_STRING_NOCR          = 0x80000000

namespace {

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::vector<u8> decode_base64(const std::string& src) {
    std::vector<u8> out;
    out.reserve(src.size() * 3 / 4);
    int buf = 0, bits = 0;
    for (char c : src) {
        if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        int v = b64_value(c);
        if (v < 0) continue; // tolerate junk
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<u8>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

static std::string strip_pem_armor(const std::string& s) {
    // Skip lines starting with "-----"
    std::string r;
    r.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        size_t eol = s.find('\n', i);
        if (eol == std::string::npos) eol = s.size();
        std::string line = s.substr(i, eol - i);
        // trim trailing \r
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 5 || line.compare(0, 5, "-----") != 0) {
            r += line;
        }
        i = eol + 1;
    }
    return r;
}

static std::vector<u8> decode_hex(const std::string& src) {
    std::vector<u8> out;
    int hi = -1;
    for (char c : src) {
        int v = hex_value(c);
        if (v < 0) continue; // skip whitespace, separators
        if (hi < 0) {
            hi = v;
        } else {
            out.push_back(static_cast<u8>((hi << 4) | v));
            hi = -1;
        }
    }
    return out;
}

static u32 crypt_string_to_binary_from_narrow(
    Marshaler& m,
    const std::string& src,
    u32 flags,
    GuestAddr out_buf,
    GuestAddr cb_ptr,
    GuestAddr skip_ptr,
    GuestAddr out_flags_ptr,
    bool wide) {
    u32 fmt = flags & 0xF;
    std::vector<u8> bin;
    switch (fmt) {
        case 0x0: // BASE64HEADER -- strip "-----..." armor lines
        case 0x3: // BASE64REQUESTHEADER
        case 0x6: // BASE64_ANY
        case 0x7: // ANY
            bin = decode_base64(strip_pem_armor(src));
            break;
        case 0x1: // BASE64
            bin = decode_base64(src);
            break;
        case 0x2: // BINARY
            bin.assign(src.begin(), src.end());
            break;
        case 0x4: // HEX
        case 0x5: // HEXASCII
        case 0x8: // HEX_ANY
        case 0xa: // HEXADDR
        case 0xb: // HEXASCIIADDR
        case 0xc: // HEXRAW
            bin = decode_hex(src);
            break;
        default:
            return 0;
    }

    u32 cb = m.read_u32(cb_ptr).value_or(0);
    (void)m.write_u32(cb_ptr, static_cast<u32>(bin.size()));
    if (skip_ptr != 0) (void)m.write_u32(skip_ptr, 0);
    if (out_flags_ptr != 0) (void)m.write_u32(out_flags_ptr, fmt);

    if (out_buf == 0) {
        return 1;
    }
    if (cb < bin.size()) {
        return 0;
    }
    if (!bin.empty()) {
        (void)m.memory().write_bytes(out_buf,
            reinterpret_cast<const Byte*>(bin.data()), bin.size());
    }
    VITREO_TRACE("[crypt32] CryptStringToBinary%s fmt=0x%x in=%zu out=%zu\n",
                 wide ? "W" : "A", fmt, src.size(), bin.size());
    return 1;
}

} // namespace

u32 Crypt32Manager::crypt_string_to_binary_a(Marshaler& m) {
    // BOOL CryptStringToBinaryA(LPCSTR pszString, DWORD cchString, DWORD dwFlags,
    //   BYTE *pbBinary, DWORD *pcbBinary, DWORD *pdwSkip, DWORD *pdwFlags)
    GuestAddr str_addr = m.arg_ptr(0);
    u32 cch = static_cast<u32>(m.arg(1));
    u32 flags = static_cast<u32>(m.arg(2));
    GuestAddr out_buf = m.arg_ptr(3);
    GuestAddr cb_ptr = m.arg_ptr(4);
    GuestAddr skip_ptr = m.arg_ptr(5);
    GuestAddr out_flags_ptr = m.arg_ptr(6);

    if (str_addr == 0 || cb_ptr == 0) return 0;

    // Read source
    std::string src;
    if (cch == 0) {
        // NUL-terminated
        for (u32 i = 0; i < (1u << 24); ++i) {
            u8 c = m.read_u8(str_addr + i).value_or(0);
            if (c == 0) break;
            src.push_back(static_cast<char>(c));
        }
    } else {
        src.resize(cch);
        for (u32 i = 0; i < cch; ++i) {
            src[i] = static_cast<char>(m.read_u8(str_addr + i).value_or(0));
        }
    }

    return crypt_string_to_binary_from_narrow(
        m, src, flags, out_buf, cb_ptr, skip_ptr, out_flags_ptr, /*wide=*/false);
}

u32 Crypt32Manager::crypt_string_to_binary_w(Marshaler& m) {
    // MS Learn: BOOL CryptStringToBinaryW(LPCWSTR, DWORD, DWORD, BYTE*, DWORD*,
    //   DWORD*, DWORD*). Same formats as A; input is UTF-16. Base64/hex/PEM are
    //   ASCII, so each wchar maps to a single narrow byte.
    GuestAddr str_addr = m.arg_ptr(0);
    u32 cch = static_cast<u32>(m.arg(1));
    u32 flags = static_cast<u32>(m.arg(2));
    GuestAddr out_buf = m.arg_ptr(3);
    GuestAddr cb_ptr = m.arg_ptr(4);
    GuestAddr skip_ptr = m.arg_ptr(5);
    GuestAddr out_flags_ptr = m.arg_ptr(6);

    if (str_addr == 0 || cb_ptr == 0) return 0;

    std::string src;
    if (cch == 0) {
        for (u32 i = 0; i < (1u << 24); ++i) {
            const u16 w = m.read_u16(str_addr + static_cast<GuestAddr>(i) * 2)
                              .value_or(0);
            if (w == 0) break;
            src.push_back(static_cast<char>(w & 0xff));
        }
    } else {
        src.resize(cch);
        for (u32 i = 0; i < cch; ++i) {
            const u16 w = m.read_u16(str_addr + static_cast<GuestAddr>(i) * 2)
                              .value_or(0);
            src[i] = static_cast<char>(w & 0xff);
        }
    }

    return crypt_string_to_binary_from_narrow(
        m, src, flags, out_buf, cb_ptr, skip_ptr, out_flags_ptr, /*wide=*/true);
}

// CryptBinaryToStringA / CryptBinaryToStringW: crypt_binary_to_string.cpp.

} // namespace vitreo::winapi::crypt32
