// SPDX-License-Identifier: LGPL-2.1-only

/// @file cert_name_to_str.cpp
/// @brief CRYPT32.dll CertNameToStrA/W: a CERT_NAME_BLOB as a display string.

#include "crypt32.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/system/crypt32/guest_block.hpp"
#include "x509_parse.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "ipc/ipc_gate.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <Security/Security.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CommonCrypto/CommonDigest.h>
#endif

namespace vitreo::winapi::inline crypt32 {

// CertFindCertificateInStore and CertGetNameString live in cert_find_names.cpp.

u32 Crypt32Manager::cert_name_to_str_a(Marshaler& m) {
    // Microsoft Learn (wincrypt!CertNameToStrA): convert CERT_NAME_BLOB DER to
    // a null-terminated ANSI string; return count includes the terminator.
    (void)m.arg(0); // encoding type ignored for X.509 Name
    const GuestAddr name_blob = m.arg_ptr(1);
    const u32 str_type = static_cast<u32>(m.arg(2));
    const GuestAddr output = m.arg_ptr(3);
    const u32 capacity = static_cast<u32>(m.arg(4));
    if (name_blob == 0) return 1;
    const bool is64 = m.cpu_is_64bit();
    const u32 cb = m.read_u32(name_blob).value_or(0);
    const GuestAddr pb = is64
        ? static_cast<GuestAddr>(m.read_u64(name_blob + 8).value_or(0))
        : static_cast<GuestAddr>(m.read_u32(name_blob + 4).value_or(0));
    if (cb == 0 || pb == 0 || cb > 0x100000u) {
        if (output != 0 && capacity != 0) (void)m.write_u8(output, 0);
        return 1;
    }
    std::vector<u8> der(cb);
    for (u32 i = 0; i < cb; ++i) {
        der[i] = m.read_u8(pb + i).value_or(0);
    }
    const std::string text = x509::format_distinguished_name(der, str_type);
    const u32 required = static_cast<u32>(text.size() + 1);
    if (output == 0 || capacity == 0) return required;
    if (capacity < required) {
        (void)m.write_u8(output, 0);
        return required;
    }
    for (usize i = 0; i < text.size(); ++i) {
        if (m.write_u8(output + i, static_cast<u8>(text[i])).is_err()) return 0;
    }
    if (m.write_u8(output + text.size(), 0).is_err()) return 0;
    return required;
}

u32 Crypt32Manager::cert_name_to_str_w(Marshaler& m) {
    (void)m.arg(0);
    const GuestAddr name_blob = m.arg_ptr(1);
    const u32 str_type = static_cast<u32>(m.arg(2));
    const GuestAddr output = m.arg_ptr(3);
    const u32 capacity = static_cast<u32>(m.arg(4));
    if (name_blob == 0) return 1;
    const bool is64 = m.cpu_is_64bit();
    const u32 cb = m.read_u32(name_blob).value_or(0);
    const GuestAddr pb = is64
        ? static_cast<GuestAddr>(m.read_u64(name_blob + 8).value_or(0))
        : static_cast<GuestAddr>(m.read_u32(name_blob + 4).value_or(0));
    if (cb == 0 || pb == 0 || cb > 0x100000u) {
        if (output != 0 && capacity != 0) (void)m.write_u16(output, 0);
        return 1;
    }
    std::vector<u8> der(cb);
    for (u32 i = 0; i < cb; ++i) {
        der[i] = m.read_u8(pb + i).value_or(0);
    }
    const std::string text = x509::format_distinguished_name(der, str_type);
    const u32 required = static_cast<u32>(text.size() + 1);
    if (output == 0 || capacity == 0) return required;
    if (capacity < required) {
        (void)m.write_u16(output, 0);
        return required;
    }
    if (m.write_wide_string(output, text).is_err()) return 0;
    return required;
}

namespace {

/// The text of a CERT_RDN_VALUE_BLOB: UTF-16 units for the wide types, one
/// character per octet for the others. T61 is read as UTF-8 first; when it is
/// not, the attempt's ERROR_NO_UNICODE_TRANSLATION stays the last error.
std::u16string rdn_value_text(u32 type, std::span<const u8> data) {
    constexpr u32 CERT_RDN_TYPE_MASK = 0xff;
    std::u16string out;
    switch (type & CERT_RDN_TYPE_MASK) {
    case 11:  // CERT_RDN_UNIVERSAL_STRING
        for (usize i = 0; i + 3 < data.size(); i += 4) {
            const u32 c = u32{data[i]} | (u32{data[i + 1]} << 8) | (u32{data[i + 2]} << 16) | (u32{data[i + 3]} << 24);
            if (c < 0x10000) {
                out.push_back(static_cast<char16_t>(c));
            } else if (c <= 0x10ffff) {
                out.push_back(static_cast<char16_t>(0xd800 + ((c - 0x10000) >> 10)));
                out.push_back(static_cast<char16_t>(0xdc00 + ((c - 0x10000) & 0x3ff)));
            } else {
                out.push_back(u'\xfffd');
            }
        }
        return out;
    case 12:  // CERT_RDN_BMP_STRING
    case 13:  // CERT_RDN_UTF8_STRING: decoded to UTF-16 by CryptDecodeObjectEx
        for (usize i = 0; i + 1 < data.size(); i += 2) {
            out.push_back(static_cast<char16_t>(data[i] | (data[i + 1] << 8)));
        }
        return out;
    case 5:  // CERT_RDN_T61_STRING
        if (auto text = utf8_to_utf16_strict({reinterpret_cast<const char*>(data.data()), data.size()})) return *text;
        set_last_error(err::kNoUnicodeTranslation);
        break;
    default: break;
    }
    out.assign(data.begin(), data.end());
    return out;
}

std::u16string read_rdn_value(Marshaler& m, u32 type) {
    const GuestAddr blob = m.arg_ptr(1);
    const u32 size = m.read_u32(blob).value_or(0);
    const GuestAddr at = static_cast<GuestAddr>(m.read_ptr(blob + (m.cpu_is_64bit() ? 8 : 4)).value_or(0));
    std::vector<u8> data(size);
    if (size != 0 && m.memory().read_bytes(at, data.data(), size).is_err()) {
        raise_access_violation(m, at, false);
        return {};
    }
    return rdn_value_text(type, data);
}

} // namespace

// DWORD CertRDNValueToStrA/W(DWORD dwValueType, PCERT_RDN_VALUE_BLOB pValue,
//     LPSTR/LPWSTR psz, DWORD csz)
// Returns the count with the terminator; a success leaves the last error alone.
// Measured (crypt_cert_functions_probe "rdnA"/"rdnW" rows): a value the wide
// function has to convert does not fit at all in a short buffer -- the string
// is empty, 1 is returned and the last error is ERROR_INSUFFICIENT_BUFFER,
// which a one-character buffer does not even set -- while one that already is
// UTF-16 is cut. The ANSI function never cuts, and stops at the first NUL.
void impl_CertRDNValueToStrW(Marshaler& m) {
    const u32 type = m.arg32(0);
    const GuestAddr out = m.arg_ptr(2);
    const u32 capacity = m.arg32(3);
    const auto write = [&](const std::u16string& units) {
        if (!units.empty() &&
            m.memory().write_bytes(out, reinterpret_cast<const Byte*>(units.data()), units.size() * 2).is_err()) {
            raise_access_violation(m, out, true);
        }
    };
    if (out != 0 && capacity == 1) {
        write(std::u16string(1, u'\0'));
        return m.set_return(1);
    }
    std::u16string text = read_rdn_value(m, type);
    if (out == 0 || capacity == 0) return m.set_return(static_cast<u32>(text.size() + 1));
    const u32 kind = type & 0xffu;
    if (text.size() >= capacity) {
        text.resize(capacity - 1);
        if (kind < 11 || kind > 13) {
            set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
            if (kind == 5) write(text);  // T61: the conversion filled the buffer before it failed
            text.clear();
        }
    }
    text.push_back(u'\0');
    write(text);
    m.set_return(static_cast<u32>(text.size()));
}

void impl_CertRDNValueToStrA(Marshaler& m) {
    const u32 type = m.arg32(0);
    const GuestAddr out = m.arg_ptr(2);
    const u32 capacity = m.arg32(3);
    std::u16string wide = read_rdn_value(m, type);
    wide.resize(std::min(wide.size(), wide.find(u'\0')));
    std::string text = utf16_to_acp(wide);
    if (out == 0 || capacity == 0) return m.set_return(static_cast<u32>(text.size() + 1));
    if (text.size() >= capacity) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        // The conversion filled the buffer before it failed.
        text.resize(capacity);
        if (m.memory().write_bytes(out, reinterpret_cast<const Byte*>(text.data()), text.size()).is_err()) {
            raise_access_violation(m, out, true);
        }
        text.clear();
    }
    if (m.memory().write_bytes(out, reinterpret_cast<const Byte*>(text.c_str()), text.size() + 1).is_err()) {
        raise_access_violation(m, out, true);
    }
    m.set_return(static_cast<u32>(text.size() + 1));
}

} // namespace vitreo::winapi::crypt32
