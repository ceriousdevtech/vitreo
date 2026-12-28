// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_hash_certificate.cpp
/// @brief CRYPT32.dll CryptHashCertificate and CryptHashCertificate2: a digest
///        of encoded bytes, named by ALG_ID or by CNG algorithm name.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/advapi32/security/crypto_internal.hpp"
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
namespace {

/// The digest @p algorithm (an upper-case CNG name) makes of @p bytes; empty
/// for a name that is not one of the hashes.
std::vector<u8> digest_of(std::string_view algorithm, const std::vector<u8>& bytes) {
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
    return digest;
}

} // namespace

// BOOL CryptHashCertificate(HCRYPTPROV_LEGACY hCryptProv, ALG_ID Algid,
//     DWORD dwFlags, const BYTE* pbEncoded, DWORD cbEncoded,
//     BYTE* pbComputedHash, DWORD* pcbComputedHash)
// Measured (crypt_cert_functions_probe "hash_*" rows): Algid 0 is SHA-1; a
// success leaves the last error alone; a short buffer is ERROR_MORE_DATA with
// the needed size, any other failure a size of 0. With no provider dwFlags is
// ignored; with one it goes to CryptCreateHash, which refuses it, and a
// PROV_RSA_FULL provider has no SHA-2. The algorithm lists are Windows' answers
// for every ALG_ID (crypt_hash_algids_probe.ps1).
u32 Crypt32Manager::crypt_hash_certificate(Marshaler& m) {
    constexpr u32 kNteBadKey = 0x80090003u;
    constexpr u32 kNteBadFlags = 0x80090009u;
    constexpr u32 PROV_RSA_FULL = 1;
    const u32 provider = static_cast<u32>(m.arg(0));
    const u32 algorithm = m.arg32(1);
    const u32 flags = m.arg32(2);
    const GuestAddr data = m.arg_ptr(3);
    const u32 size = m.arg32(4);
    const GuestAddr out = m.arg_ptr(5);
    const GuestAddr out_size = m.arg_ptr(6);
    auto fail = [&](u32 error) {
        (void)m.write_u32(out_size, 0);
        set_last_error(error);
        return 0u;
    };
    u32 provider_type = 0;
    if (provider != 0) {
        auto& state = capi::crypt_state();
        std::lock_guard<std::mutex> lock(state.mtx);
        const auto found = state.providers.find(provider);
        if (found == state.providers.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        provider_type = found->second.type;
    }
    std::string_view name;
    bool sha2 = false;
    switch (algorithm) {
    case 0:                                        // the default
    case 0x8004: name = "SHA1"; break;             // CALG_SHA1
    case 0x8001: name = "MD2"; break;              // CALG_MD2
    case 0x8002: name = "MD4"; break;              // CALG_MD4
    case 0x8003: name = "MD5"; break;              // CALG_MD5
    case 0x800c: name = "SHA256"; sha2 = true; break;  // CALG_SHA_256
    case 0x800d: name = "SHA384"; sha2 = true; break;  // CALG_SHA_384
    case 0x800e: name = "SHA512"; sha2 = true; break;  // CALG_SHA_512
    case 0x4c02:                                   // CALG_SCHANNEL_MASTER_HASH
    case 0x8005:                                   // CALG_MAC
    case 0x8009:                                   // CALG_HMAC
    case 0x800a: return fail(kNteBadKey);          // CALG_TLS1PRF: keyed hashes
    case 0x8008: return fail(error_codes::ERROR_INVALID_HANDLE);  // CALG_SSL3_SHAMD5: nothing hashes into it
    case 0x2200:                                   // CALG_DSS_SIGN
    case 0x2400:                                   // CALG_RSA_SIGN
    case 0x6601:                                   // CALG_DES
    case 0x6602:                                   // CALG_RC2
    case 0x6603:                                   // CALG_3DES
    case 0x6609:                                   // CALG_3DES_112
    case 0x660c:                                   // CALG_CYLINK_MEK
    case 0x660e:                                   // CALG_AES_128
    case 0x660f:                                   // CALG_AES_192
    case 0x6610:                                   // CALG_AES_256
    case 0x6801:                                   // CALG_RC4
    case 0xa400:                                   // CALG_RSA_KEYX
    case 0xaa01:                                   // CALG_DH_SF
    case 0xaa02:                                   // CALG_DH_EPHEM: known, but no hashes
        return fail(error_codes::ERROR_NOT_SUPPORTED);
    default: return fail(crypt32::err::kNteBadAlgid);
    }
    if (provider != 0 && flags != 0) return fail(kNteBadFlags);
    if (sha2 && provider_type == PROV_RSA_FULL) return fail(crypt32::err::kNteBadAlgid);
    std::vector<u8> bytes(size);
    if (size != 0 && m.memory().read_bytes(data, bytes.data(), size).is_err()) {
        crypt32::raise_access_violation(m, data, false);
        return 0;
    }
    const std::vector<u8> digest = digest_of(name, bytes);
    const u32 capacity = m.read_u32(out_size).value_or(0);
    (void)m.write_u32(out_size, static_cast<u32>(digest.size()));
    if (out == 0) return 1;
    if (capacity < digest.size()) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        return 0;
    }
    if (m.memory().write_bytes(out, digest.data(), digest.size()).is_err()) {
        crypt32::raise_access_violation(m, out, true);
        return 0;
    }
    return 1;
}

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
    const std::vector<u8> digest = digest_of(algorithm, bytes);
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
