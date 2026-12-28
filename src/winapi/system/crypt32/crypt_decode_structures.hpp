// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crypt_decode_structures.hpp
/// @brief CryptDecodeObjectEx: the certificate structures -- names, name
///        values, alternate names, key identifiers, policies, constraints,
///        bit and octet strings, public keys.
///
/// Every layout, size and error is Windows' own, measured by
/// tools/oracle_probe/crypt_cert_functions_probe.c at both pointer widths.

#include "winapi/system/crypt32/guest_block.hpp"

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string_view>

namespace vitreo::winapi::inline crypt32 {

/// The structure types, by their lpszStructType number (wincrypt.h).
enum class CertStructure : u32 {
    NameValue = 6,             ///< X509_NAME_VALUE -> CERT_NAME_VALUE
    Name = 7,                  ///< X509_NAME -> CERT_NAME_INFO
    PublicKeyInfo = 8,         ///< X509_PUBLIC_KEY_INFO -> CERT_PUBLIC_KEY_INFO
    AuthorityKeyId = 9,        ///< X509_AUTHORITY_KEY_ID -> CERT_AUTHORITY_KEY_ID_INFO
    AlternateName = 12,        ///< X509_ALTERNATE_NAME -> CERT_ALT_NAME_INFO
    KeyUsage = 14,             ///< X509_KEY_USAGE -> CRYPT_BIT_BLOB
    BasicConstraints2 = 15,    ///< X509_BASIC_CONSTRAINTS2 -> CERT_BASIC_CONSTRAINTS2_INFO
    CertPolicies = 16,         ///< X509_CERT_POLICIES -> CERT_POLICIES_INFO
    UnicodeName = 20,          ///< X509_UNICODE_NAME -> CERT_NAME_INFO, UTF-16 values
    UnicodeNameValue = 24,     ///< X509_UNICODE_NAME_VALUE -> CERT_NAME_VALUE, UTF-16
    OctetString = 25,          ///< X509_OCTET_STRING -> CRYPT_DATA_BLOB
    Bits = 26,                 ///< X509_BITS -> CRYPT_BIT_BLOB
    AuthorityKeyId2 = 31,      ///< X509_AUTHORITY_KEY_ID2 -> CERT_AUTHORITY_KEY_ID2_INFO
};

/// The structure a type number or an extension's OID names; nullopt for a
/// type this file does not decode.
[[nodiscard]] std::optional<CertStructure> certificate_structure(u32 type_number);
[[nodiscard]] std::optional<CertStructure> certificate_structure(std::string_view oid);

/// What is being decoded.
struct EncodedObject {
    std::span<const u8> bytes;
    GuestAddr address{0};   ///< where the caller's copy of `bytes` is
    bool no_copy{false};    ///< CRYPT_DECODE_NOCOPY_FLAG: blobs may point into it
};

struct DecodeStatus {
    bool ok{false};
    u32 last_error{0};      ///< a success can leave ERROR_NO_UNICODE_TRANSLATION
    const char* unimplemented{nullptr};  ///< the case to report, when there is one
};

/// Lay @p object out in @p block as Windows does. The block's size is the
/// structure's size.
[[nodiscard]] DecodeStatus decode_certificate_structure(CertStructure structure,
                                                        const EncodedObject& object,
                                                        GuestBlock& block);

} // namespace vitreo::winapi::crypt32
