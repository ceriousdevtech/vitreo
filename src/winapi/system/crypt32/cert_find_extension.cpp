// SPDX-License-Identifier: LGPL-2.1-only

/// @file cert_find_extension.cpp
/// @brief CRYPT32.dll CertFindExtension: scan a CERT_EXTENSION array by OID.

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

// Microsoft Learn (wincrypt!CertFindExtension): scan CERT_EXTENSION array by OID.
GuestAddr Crypt32Manager::cert_find_extension(Marshaler& m) {
    const GuestAddr oid_ptr = m.arg_ptr(0);
    const u32 count = static_cast<u32>(m.arg(1));
    const GuestAddr extensions = m.arg_ptr(2);
    if (oid_ptr == 0 || extensions == 0 || count == 0) {
        return 0;
    }
    auto oid_r = m.read_ansi_string(oid_ptr);
    if (oid_r.is_err()) return 0;
    const std::string& want = oid_r.value();
    const bool is64 = m.cpu_is_64bit();
    const u32 ext_size = is64 ? 32u : 16u;
    const u32 oid_off = 0;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr ext = extensions + i * ext_size;
        GuestAddr psz = 0;
        if (is64) {
            psz = m.read_u64(ext + oid_off).value_or(0);
        } else {
            psz = m.read_u32(ext + oid_off).value_or(0);
        }
        if (psz == 0) continue;
        auto got = m.read_ansi_string(psz);
        if (got.is_ok() && got.value() == want) {
            return ext;
        }
    }
    return 0;
}

} // namespace vitreo::winapi::crypt32
