// SPDX-License-Identifier: LGPL-2.1-only

/// @file catalog_admin.cpp
/// @brief wintrust.dll catalog administrator contexts and file hashes:
/// CryptCATAdminAcquireContext(2), CryptCATAdminReleaseContext and
/// CryptCATAdminCalcHashFromFileHandle(2).
///
/// Contract: Learn mscat.h for each function; the hash each file kind gets,
/// the error order and the last-error rules were measured on Windows 11 by
/// tools/oracle_probe/wine_staples_crypt_probe.c (cat_* rows,
/// tests/oracle_data/wine_staples_crypt_probe{32,64}.expected, x86 = x64)
/// over the tests/winapi/crypt32/fixtures files.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <cctype>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kErrorInsufficientBuffer = 122;
constexpr u32 kErrorFileInvalid = 1006;
/// FILE_READ_DATA, or GENERIC_READ as the handle table keeps it unmapped.
constexpr u32 kFileReadData = 0x0001 | 0x80000000u | 0x10000000u;  // | GENERIC_READ | GENERIC_ALL

[[nodiscard]] bool iequals(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

[[nodiscard]] u32 digest_size(const std::string& algorithm) {
    return algorithm == "SHA256" ? CC_SHA256_DIGEST_LENGTH : CC_SHA1_DIGEST_LENGTH;
}

/// The SIP digest a catalog member carries: the Authenticode image hash of a
/// PE, the cabinet SIP's hash of a cabinet (its signed ranges, or for an
/// unsigned cabinet everything but CFHEADER.reserved1), else a flat hash of
/// the file -- an MSI package included (measured: msi_sha1.msi hashes flat).
[[nodiscard]] std::vector<u8> sip_digest(std::span<const u8> image, const std::string& algorithm) {
    std::vector<std::pair<usize, usize>> ranges;
    if (authenticode::is_pe_image(image)) {
        ranges = authenticode::pe_digest_ranges(image);
    } else if (authenticode::is_cab_image(image)) {
        ranges = authenticode::cab_digest_ranges(image);
        if (ranges.empty() && image.size() >= 8) {
            ranges = {{0, 4}, {8, image.size()}};
        }
    }
    if (ranges.empty()) ranges = {{0, image.size()}};
    std::vector<u8> out(digest_size(algorithm));
    if (algorithm == "SHA256") {
        CC_SHA256_CTX ctx;
        CC_SHA256_Init(&ctx);
        for (const auto& [begin, end] : ranges)
            CC_SHA256_Update(&ctx, image.data() + begin, static_cast<CC_LONG>(end - begin));
        CC_SHA256_Final(out.data(), &ctx);
    } else {
        CC_SHA1_CTX ctx;
        CC_SHA1_Init(&ctx);
        for (const auto& [begin, end] : ranges)
            CC_SHA1_Update(&ctx, image.data() + begin, static_cast<CC_LONG>(end - begin));
        CC_SHA1_Final(out.data(), &ctx);
    }
    return out;
}

} // namespace

bool Crypt32Manager::is_cat_admin(u64 handle) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cat_admins.contains(handle);
}

// BOOL CryptCATAdminAcquireContext(HCATADMIN* phCatAdmin, const GUID*
//     pgSubsystem, DWORD dwFlags) -- stdcall 12. SHA-1.
// BOOL CryptCATAdminAcquireContext2(HCATADMIN* phCatAdmin, const GUID*
//     pgSubsystem, PCWSTR pwszHashAlgorithm, PCCERT_STRONG_SIGN_PARA
//     pStrongHashPolicy, DWORD dwFlags) -- stdcall 20.
// Learn: phCatAdmin must not be NULL and dwFlags must be 0
// (ERROR_INVALID_PARAMETER); an unknown algorithm is NTE_BAD_ALGID; the
// default algorithm is SHA-1. Measured: the failures above leave
// *phCatAdmin as it was; the algorithm names SHA1 and SHA256 are accepted
// in any case, SHA384, SHA512 and MD5 are NTE_BAD_ALGID (the handle
// NULLed), and so is a strong-signature policy (szOID_CERT_STRONG_SIGN_OS_1,
// with or without an algorithm); any subsystem GUID is accepted; success
// leaves the last error.
u32 Crypt32Manager::cat_admin_acquire_context(Marshaler& m, bool version2) {
    const GuestAddr out = m.arg_ptr(0);
    (void)m.arg_ptr(1);  // pgSubsystem: catalogs are not grouped by subsystem here
    const GuestAddr algorithm_ptr = version2 ? m.arg_ptr(2) : 0;
    const GuestAddr policy = version2 ? m.arg_ptr(3) : 0;
    const u32 flags = m.arg32(version2 ? 4 : 2);
    if (out == 0 || flags != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    std::string algorithm = "SHA1";
    if (algorithm_ptr != 0) {
        const std::string name = m.read_wide_string(algorithm_ptr).value_or(std::string{});
        if (iequals(name, "SHA1")) algorithm = "SHA1";
        else if (iequals(name, "SHA256")) algorithm = "SHA256";
        else algorithm.clear();
    }
    if (algorithm.empty() || policy != 0) {
        (void)m.write_ptr(out, 0);
        set_last_error(crypt32::err::kNteBadAlgid);
        return 0;
    }
    u64 handle = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        handle = m_next_cat_admin += 0x10;
        m_cat_admins[handle] = algorithm;
    }
    (void)m.write_ptr(out, handle);
    return 1;
}

// BOOL CryptCATAdminReleaseContext(HCATADMIN, DWORD dwFlags) -- stdcall 8.
// Measured: NULL is ERROR_INVALID_PARAMETER; success leaves the last error.
u32 Crypt32Manager::cat_admin_release_context(Marshaler& m) {
    const u64 handle = m.arg(0);
    (void)m.arg32(1);
    std::lock_guard<std::mutex> lock(m_mutex);
    if (handle == 0 || m_cat_admins.erase(handle) == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    return 1;
}

// BOOL CryptCATAdminCalcHashFromFileHandle(HANDLE hFile, DWORD* pcbHash,
//     BYTE* pbHash, DWORD dwFlags) -- stdcall 16, SHA-1.
// BOOL CryptCATAdminCalcHashFromFileHandle2(HCATADMIN, HANDLE hFile,
//     DWORD* pcbHash, BYTE* pbHash, DWORD dwFlags) -- stdcall 20, the
//     context's algorithm.
// Learn: hFile must be a valid file handle, pcbHash not NULL and dwFlags 0
// (ERROR_INVALID_PARAMETER); a buffer that is too small is
// ERROR_INSUFFICIENT_BUFFER with the size needed; a NULL pbHash asks for
// the size. Measured: a context, file handle, size pointer or flag that is
// wrong is ERROR_INVALID_PARAMETER with *pcbHash untouched; a size query
// returns TRUE with ERROR_INSUFFICIENT_BUFFER and needs no file content (an
// empty file answers it); a short buffer is FALSE / ERROR_INSUFFICIENT_BUFFER
// with the size; a handle without read access ERROR_ACCESS_DENIED; an empty
// file ERROR_FILE_INVALID; success sets the last error to 0. The hash does
// not depend on the file position, which is left at 0 -- at the end of the
// cabinet (CFHEADER.cbCabinet) for a cabinet.
u32 Crypt32Manager::cat_admin_calc_hash_from_file_handle(Marshaler& m, bool version2) {
    const usize base = version2 ? 1 : 0;
    const u64 admin = version2 ? m.arg(0) : 0;
    const Handle file = static_cast<Handle>(m.arg(base));
    const GuestAddr size_ptr = m.arg_ptr(base + 1);
    const GuestAddr hash_out = m.arg_ptr(base + 2);
    const u32 flags = m.arg32(base + 3);
    auto fail = [](u32 error) {
        set_last_error(error);
        return 0u;
    };
    std::string algorithm = "SHA1";
    if (version2) {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_cat_admins.find(admin);
        if (it == m_cat_admins.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
        algorithm = it->second;
    }
    if (flags != 0 || size_ptr == 0 || file == 0 || file == 0xFFFFFFFFu ||
        m_files == nullptr || m_files->handle_table().get_type(file) != HandleType::File ||
        m_files->vfs_handle_for(file) == capsule::INVALID_FILE_HANDLE) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    const u32 needed = digest_size(algorithm);
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    if (hash_out == 0) {
        (void)m.write_u32(size_ptr, needed);
        set_last_error(kErrorInsufficientBuffer);
        return 1;
    }
    if (capacity < needed) {
        (void)m.write_u32(size_ptr, needed);
        return fail(kErrorInsufficientBuffer);
    }
    const u32 granted = m_files->handle_table().get_access(file);
    if ((granted & kFileReadData) == 0 && granted != HandleAccess::All) {
        return fail(error_codes::ERROR_ACCESS_DENIED);
    }
    auto& vfs = m_files->vfs();
    const auto vfs_handle = m_files->vfs_handle_for(file);
    auto end = vfs.seek(vfs_handle, 0, capsule::SeekOrigin::End);
    if (end.is_err()) return fail(error_codes::ERROR_ACCESS_DENIED);
    std::vector<u8> image(static_cast<usize>(end.value()));
    if (image.empty()) return fail(kErrorFileInvalid);
    if (vfs.seek(vfs_handle, 0, capsule::SeekOrigin::Begin).is_err()) return fail(error_codes::ERROR_ACCESS_DENIED);
    usize offset = 0;
    while (offset < image.size()) {
        auto got = vfs.read(vfs_handle, std::span<u8>(image).subspan(offset));
        if (got.is_err() || got.value() == 0) {
            (void)vfs.seek(vfs_handle, 0, capsule::SeekOrigin::Begin);
            return fail(error_codes::ERROR_ACCESS_DENIED);
        }
        offset += got.value();
    }
    const std::vector<u8> digest = sip_digest(image, algorithm);
    u64 position = 0;
    if (authenticode::is_cab_image(image) && image.size() >= 12) {
        const u32 cabinet = static_cast<u32>(image[8]) | (static_cast<u32>(image[9]) << 8) |
                            (static_cast<u32>(image[10]) << 16) | (static_cast<u32>(image[11]) << 24);
        position = std::min<u64>(cabinet, image.size());
    }
    (void)vfs.seek(vfs_handle, static_cast<i64>(position), capsule::SeekOrigin::Begin);
    if (m.memory().write_bytes(hash_out, digest.data(), digest.size()).is_err()) {
        return fail(error_codes::ERROR_NOACCESS);
    }
    (void)m.write_u32(size_ptr, needed);
    set_last_error(0);
    return 1;
}

} // namespace vitreo::winapi::crypt32
