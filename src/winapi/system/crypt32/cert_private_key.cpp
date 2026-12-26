// SPDX-License-Identifier: LGPL-2.1-only

/// @file cert_private_key.cpp
/// @brief CRYPT32.dll CryptAcquireCertificatePrivateKey: no certificate carries a key.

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

// BOOL CryptAcquireCertificatePrivateKey(PCCERT_CONTEXT, DWORD, void*,
//     HCRYPTPROV_OR_NCRYPT_KEY_HANDLE*, DWORD* pdwKeySpec, BOOL* pfCallerFree)
u32 Crypt32Manager::crypt_acquire_certificate_private_key(Marshaler& m) {
    constexpr u32 kCryptENoKeyProperty = 0x8009200Bu;
    const GuestAddr key = m.arg_ptr(3);
    const GuestAddr spec = m.arg_ptr(4);
    const GuestAddr caller_free = m.arg_ptr(5);
    if (key != 0) (void)m.write_ptr(key, 0);   // HCRYPTPROV_OR_NCRYPT_KEY_HANDLE is pointer-sized
    if (spec != 0) (void)m.write_u32(spec, 0);
    if (caller_free != 0) (void)m.write_u32(caller_free, 0);
    set_last_error(kCryptENoKeyProperty);
    return 0;
}

} // namespace vitreo::winapi::crypt32
