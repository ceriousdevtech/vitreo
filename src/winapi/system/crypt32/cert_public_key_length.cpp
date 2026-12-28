// SPDX-License-Identifier: LGPL-2.1-only
/// @file cert_public_key_length.cpp
/// @brief CRYPT32.dll CertGetPublicKeyLength.

#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/system/crypt32/x509_parse.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <span>
#include <string>
#include <string_view>

namespace vitreo::winapi::inline crypt32 {
namespace {

constexpr u32 kNteBadLen = 0x80090004u;
constexpr u32 kNteBadPublicKey = 0x80090015u;
constexpr u32 kStatusInvalidParameter = 0xC000000Du;
constexpr u32 kMinimumRsaBits = 512;

struct NamedCurve {
    std::string_view oid;
    u32 bits;
    bool host_checks_points;
};
constexpr NamedCurve kCurves[] = {
    {"1.2.840.10045.3.1.7", 256, true},  // NIST P-256
    {"1.3.132.0.34", 384, true},         // NIST P-384
    {"1.3.132.0.35", 521, true},         // NIST P-521
    {"1.3.132.0.10", 256, false},        // secp256k1
};

/// True when @p point, 04 || X || Y, is a point of @p curve.
bool is_point_of(const NamedCurve& curve, std::span<const u8> point) {
    const usize field = (curve.bits + 7u) / 8u;
    if (point.size() != 1 + 2 * field || point[0] != 0x04) return false;
    if (!curve.host_checks_points) {
        return std::any_of(point.begin() + 1, point.end(), [](u8 b) { return b != 0; });
    }
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, point.data(), static_cast<CFIndex>(point.size()));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass};
    const void* values[] = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic};
    CFDictionaryRef attributes = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 2,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SecKeyRef key = SecKeyCreateWithData(data, attributes, nullptr);
    CFRelease(attributes);
    CFRelease(data);
    if (key == nullptr) return false;
    CFRelease(key);
    return true;
}

/// The key's length in bits, or 0 with @p error set. Measured
/// (crypt_cert_functions_probe "keylen" and "keyinfo" rows): an EC key needs a
/// named curve and a point on it; any other algorithm is read as an
/// RSAPublicKey, whatever its OID, and a modulus below 512 bits is refused.
u32 public_key_length(const x509::PublicKeyInfo& key, u32& error) {
    if (key.algorithm.oid == "1.2.840.10045.2.1") {  // szOID_ECC_PUBLIC_KEY
        std::span<const u8> rest(key.algorithm.parameters);
        x509::Element curve_oid;
        error = kNteBadPublicKey;
        if (x509::next_element(rest, curve_oid) != 0 || curve_oid.tag != 0x06) return 0;
        const std::string name = x509::oid_to_string(curve_oid.content);
        const auto curve = std::find_if(std::begin(kCurves), std::end(kCurves),
                                        [&](const NamedCurve& c) { return c.oid == name; });
        if (curve == std::end(kCurves)) return 0;
        error = kStatusInvalidParameter;
        return is_point_of(*curve, key.key) ? curve->bits : 0;
    }
    std::span<const u8> rest(key.key);
    x509::Element sequence, modulus;
    error = x509::kCryptEAsn1Eod;
    if (rest.empty()) return 0;
    error = x509::kCryptEAsn1BadTag;
    if (rest[0] != 0x30) return 0;
    if ((error = x509::next_element(rest, sequence)) != 0) return 0;
    rest = sequence.content;
    if ((error = x509::next_element(rest, modulus)) != 0) return 0;
    error = x509::kCryptEAsn1BadTag;
    if (modulus.tag != 0x02) return 0;
    const auto top = std::find_if(modulus.content.begin(), modulus.content.end(), [](u8 b) { return b != 0; });
    u32 bits = 0;
    if (top != modulus.content.end()) {
        bits = static_cast<u32>(modulus.content.end() - top - 1) * 8;
        for (u32 octet = *top; octet != 0; octet >>= 1) ++bits;
    }
    error = kNteBadLen;
    return bits < kMinimumRsaBits ? 0 : bits;
}

} // namespace

// DWORD CertGetPublicKeyLength(DWORD dwCertEncodingType,
//     PCERT_PUBLIC_KEY_INFO pPublicKey)
// Success sets the last error to 0. The certificate encoding type counts, or
// the message encoding type when that is 0; anything but the ASN.1 one is
// ERROR_FILE_NOT_FOUND.
void impl_CertGetPublicKeyLength(Marshaler& m) {
    const u32 encoding = m.arg32(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 kind = (encoding & 0xffffu) != 0 ? encoding & 0xffffu : encoding >> 16;
    if (kind != 1) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    bool readable = info != 0;
    const auto blob = [&](GuestAddr at) {
        const u32 size = m.read_u32(at).value_or(0);
        const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(at + ps).value_or(0));
        std::vector<u8> out(size);
        if (size != 0 && m.memory().read_bytes(data, out.data(), size).is_err()) readable = false;
        return out;
    };
    x509::PublicKeyInfo key;
    if (readable) {
        const GuestAddr oid = static_cast<GuestAddr>(m.read_ptr(info).value_or(0));
        if (oid != 0) key.algorithm.oid = m.read_ansi_string(oid, 128).value_or(std::string{});
        key.algorithm.parameters = blob(info + ps);
        key.key = blob(info + 3 * ps);
    }
    if (!readable) {
        raise_access_violation(m, info, false);
        m.set_return(0);
        return;
    }
    u32 error = 0;
    const u32 bits = public_key_length(key, error);
    set_last_error(bits != 0 ? 0u : error);
    m.set_return(bits);
}

} // namespace vitreo::winapi::crypt32
