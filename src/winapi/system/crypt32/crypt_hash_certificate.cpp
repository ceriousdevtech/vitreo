// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_hash_certificate.cpp
/// @brief CRYPT32.dll CryptHashCertificate2: a CNG-named digest of encoded bytes.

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

// BOOL CryptHashCertificate2(LPCWSTR pwszCNGHashAlgid, DWORD dwFlags,
//     void* pvReserved, const BYTE* pbEncoded, DWORD cbEncoded,
//     BYTE* pbComputedHash, DWORD* pcbComputedHash)
// Measured (crypt_misc_probe "hash" rows): CNG algorithm names are
// case-insensitive; an unknown one is STATUS_NOT_FOUND with *pcb = 0; a
// short buffer is ERROR_MORE_DATA; dwFlags is ignored; only the first
// successful call in a process sets the last error (to 0).
u32 Crypt32Manager::crypt_hash_certificate2(Marshaler& m) {
    constexpr u32 kStatusNotFound = 0xC0000225u;
    const GuestAddr name_ptr = m.arg_ptr(0);
    const GuestAddr data = m.arg_ptr(3);
    const u32 size = m.arg32(4);
    const GuestAddr out = m.arg_ptr(5);
    const GuestAddr out_size = m.arg_ptr(6);
    auto name = m.read_wide_string(name_ptr, 64);
    std::string algorithm = name.is_ok() ? name.value() : std::string{};
    for (char& c : algorithm) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::vector<u8> bytes(size);
    if (size != 0 && m.memory().read_bytes(data, reinterpret_cast<Byte*>(bytes.data()), size).is_err()) {
        crypt32::raise_access_violation(m, data, false);
        return 0;
    }
    std::vector<u8> digest;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    auto run = [&](usize length, unsigned char* (*fn)(const void*, CC_LONG, unsigned char*)) {
        digest.resize(length);
        fn(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    };
    if (algorithm == "SHA1") run(CC_SHA1_DIGEST_LENGTH, CC_SHA1);
    else if (algorithm == "SHA256") run(CC_SHA256_DIGEST_LENGTH, CC_SHA256);
    else if (algorithm == "SHA384") run(CC_SHA384_DIGEST_LENGTH, CC_SHA384);
    else if (algorithm == "SHA512") run(CC_SHA512_DIGEST_LENGTH, CC_SHA512);
    else if (algorithm == "MD5") run(CC_MD5_DIGEST_LENGTH, CC_MD5);
    else if (algorithm == "MD4") run(CC_MD4_DIGEST_LENGTH, CC_MD4);
    else if (algorithm == "MD2") run(CC_MD2_DIGEST_LENGTH, CC_MD2);
#pragma clang diagnostic pop
    if (digest.empty()) {
        (void)m.write_u32(out_size, 0);
        set_last_error(kStatusNotFound);
        return 0;
    }
    const u32 capacity = m.read_u32(out_size).value_or(0);
    (void)m.write_u32(out_size, static_cast<u32>(digest.size()));
    if (out != 0) {
        if (capacity < digest.size()) {
            set_last_error(error_codes::ERROR_MORE_DATA);
            return 0;
        }
        (void)m.memory().write_bytes(out, reinterpret_cast<const Byte*>(digest.data()), digest.size());
    }
    // Only the first successful call in the process clears the last error
    // (crypt_misc_probe: "hash SHA1" 0, every later row 0xdead).
    std::call_once(m_hash_certificate2_once, [] { set_last_error(0); });
    return 1;
}

} // namespace vitreo::winapi::crypt32
