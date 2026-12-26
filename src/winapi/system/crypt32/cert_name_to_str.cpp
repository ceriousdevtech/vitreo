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

} // namespace vitreo::winapi::crypt32
