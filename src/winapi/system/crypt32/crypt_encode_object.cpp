// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_encode_object.cpp
/// @brief CryptEncodeObject and CryptEncodeObjectEx.
///
/// Contract: Learn wincrypt!CryptEncodeObject / CryptEncodeObjectEx and the
/// structures of each lpszStructType; every output byte, size and error
/// below was measured on Windows 11 by tools/oracle_probe/
/// wine_staples_crypt_probe.c (tests/oracle_data/wine_staples_crypt_probe
/// {32,64}.expected, enc_* / encex_* rows; x86 = x64) and
/// crypt_encode_signed_probe.c (crypt_encode_signed_probe.expected; the signed
/// structures, identifiers, bit strings, pfnAlloc).
///
/// Implemented structure types: X509_CERT, X509_CERT_TO_BE_SIGNED,
/// X509_CERT_CRL_TO_BE_SIGNED, X509_CERT_REQUEST_TO_BE_SIGNED,
/// X509_EXTENSIONS, X509_PUBLIC_KEY_INFO, PKCS_UTC_TIME,
/// RSA_CSP_PUBLICKEYBLOB, X509_OCTET_STRING, X509_BITS, X509_INTEGER,
/// X509_MULTI_BYTE_INTEGER, X509_ENUMERATED, X509_CHOICE_OF_TIME,
/// X509_ENHANCED_KEY_USAGE, X509_MULTI_BYTE_UINT, PKCS_RSA_PRIVATE_KEY,
/// PKCS_PRIVATE_KEY_INFO, X509_BITS_WITHOUT_TRAILING_ZEROES,
/// CNG_RSA_PUBLIC_KEY_BLOB, X509_OBJECT_IDENTIFIER,
/// X509_ALGORITHM_IDENTIFIER, CNG_RSA_PRIVATE_KEY_BLOB, and the OIDs
/// szOID_RSA_signingTime and szOID_ENHANCED_KEY_USAGE. Any other type fails
/// with ERROR_FILE_NOT_FOUND (Learn: no encoding function for the type) and
/// one UNIMPLEMENTED line.
///
/// Known differences: Windows lets a few malformed identifiers ("1", "3.1",
/// "1..2", "1.40") into PKCS_PRIVATE_KEY_INFO, which are refused here, follows
/// no rule for X509_BITS_WITHOUT_TRAILING_ZEROES with nine or more unused
/// bits, and leaves part of the encoding in a buffer that is too short.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "x509_parse.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kCryptEBadEncode = 0x80092002u;
constexpr u32 kCryptEAsn1BadArgs = 0x80093109u;
constexpr u32 kCryptEAsn1Large = 0x80093104u;

void append_length(std::vector<u8>& out, usize length) {
    if (length < 0x80) {
        out.push_back(static_cast<u8>(length));
        return;
    }
    u8 bytes[8];
    int n = 0;
    while (length != 0) {
        bytes[n++] = static_cast<u8>(length & 0xFF);
        length >>= 8;
    }
    out.push_back(static_cast<u8>(0x80 | n));
    while (n > 0) out.push_back(bytes[--n]);
}

[[nodiscard]] std::vector<u8> tlv(u8 tag, const std::vector<u8>& value) {
    std::vector<u8> out{tag};
    append_length(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
    return out;
}

void append(std::vector<u8>& out, const std::vector<u8>& more) {
    out.insert(out.end(), more.begin(), more.end());
}

/// INTEGER contents of an unsigned big-endian magnitude: leading zeros
/// dropped, one 0x00 put back when the top bit is set; empty input is 0.
[[nodiscard]] std::vector<u8> unsigned_integer(std::vector<u8> be) {
    usize skip = 0;
    while (skip + 1 < be.size() && be[skip] == 0) ++skip;
    be.erase(be.begin(), be.begin() + static_cast<std::ptrdiff_t>(skip));
    if (be.empty()) be.push_back(0);
    if ((be.front() & 0x80) != 0) be.insert(be.begin(), 0);
    return be;
}

/// INTEGER contents of a two's-complement big-endian value, minimal.
[[nodiscard]] std::vector<u8> signed_integer(std::vector<u8> be) {
    if (be.empty()) return {};
    usize skip = 0;
    while (skip + 1 < be.size() &&
           ((be[skip] == 0x00 && (be[skip + 1] & 0x80) == 0) ||
            (be[skip] == 0xFF && (be[skip + 1] & 0x80) != 0))) {
        ++skip;
    }
    be.erase(be.begin(), be.begin() + static_cast<std::ptrdiff_t>(skip));
    return be;
}

[[nodiscard]] std::vector<u8> reversed(std::vector<u8> v) {
    std::reverse(v.begin(), v.end());
    return v;
}

using Encoded = std::optional<std::vector<u8>>;

/// Algorithms whose missing parameters stay missing, by where they stand
/// (measured with every CryptEnumOIDInfo entry: "without_null" rows).
/// Everywhere else a NULL (05 00) takes their place.
constexpr std::array<std::string_view, 15> kSignaturesWithoutNull = {
    "1.2.840.10040.4.3", "1.3.14.3.2.13", "1.3.14.3.2.27", "2.16.840.1.101.2.1.1.19", "1.2.840.10045.4.1",
    "1.2.840.10045.4.3.2", "1.2.840.10045.4.3.3", "1.2.840.10045.4.3.4", "2.16.840.1.101.3.4.3.17",
    "2.16.840.1.101.3.4.3.18", "2.16.840.1.101.3.4.3.19", "1.3.6.1.5.5.7.6.40", "1.3.6.1.5.5.7.6.45",
    "1.3.6.1.5.5.7.6.46", "1.3.6.1.5.5.7.6.49",
};
constexpr std::array<std::string_view, 51> kKeysWithoutNull = {
    "1.2.840.10040.4.1", "1.2.840.10046.2.1", "1.3.14.3.2.12", "1.2.840.113549.1.3.1",
    "2.16.840.1.101.2.1.1.20", "1.2.840.113549.1.9.16.3.5", "2.16.840.1.101.3.4.3.17",
    "2.16.840.1.101.3.4.3.18", "2.16.840.1.101.3.4.3.19", "2.16.840.1.101.3.4.4.1", "2.16.840.1.101.3.4.4.2",
    "2.16.840.1.101.3.4.4.3", "1.3.6.1.5.5.7.6.59", "1.3.6.1.5.5.7.6.58", "1.3.6.1.5.5.7.6.63",
    "1.3.6.1.5.5.7.6.40", "1.3.6.1.5.5.7.6.45", "1.3.6.1.5.5.7.6.46", "1.3.6.1.5.5.7.6.49",
    "1.3.36.3.3.2.8.1.1.1", "1.3.36.3.3.2.8.1.1.2", "1.3.36.3.3.2.8.1.1.3", "1.3.36.3.3.2.8.1.1.4",
    "1.3.36.3.3.2.8.1.1.5", "1.3.36.3.3.2.8.1.1.6", "1.3.36.3.3.2.8.1.1.7", "1.3.36.3.3.2.8.1.1.8",
    "1.3.36.3.3.2.8.1.1.9", "1.3.36.3.3.2.8.1.1.10", "1.3.36.3.3.2.8.1.1.11", "1.3.36.3.3.2.8.1.1.12",
    "1.3.36.3.3.2.8.1.1.13", "1.3.36.3.3.2.8.1.1.14", "1.2.156.11235.1.1.2.1", "1.2.840.10045.3.1.1",
    "1.2.840.10045.3.1.2", "1.2.840.10045.3.1.3", "1.2.840.10045.3.1.4", "1.2.840.10045.3.1.5",
    "1.2.840.10045.3.1.6", "1.2.840.10045.3.1.7", "1.3.132.0.8", "1.3.132.0.9", "1.3.132.0.10",
    "1.3.132.0.30", "1.3.132.0.31", "1.3.132.0.32", "1.3.132.0.33", "1.3.132.0.34", "1.3.132.0.35",
    "2.23.43.1.4.9",
};
enum class Use { Plain, Signature, PublicKey, PrivateKey };

/// Reads the guest structures the encoders take. What cannot be encoded comes
/// back as nullopt, with the call's last error in `error`.
struct Reader {
    Marshaler& m;
    bool is64;
    u32& error;
    std::nullopt_t fail(u32 e) const { error = e; return std::nullopt; }
    [[nodiscard]] u32 ps() const { return is64 ? 8u : 4u; }
    [[nodiscard]] u32 u32_at(GuestAddr a) const { return m.read_u32(a).value_or(0); }
    [[nodiscard]] GuestAddr ptr_at(GuestAddr a) const {
        return static_cast<GuestAddr>(m.read_ptr(a).value_or(0));
    }
    [[nodiscard]] std::vector<u8> bytes(GuestAddr a, u32 n) const {
        std::vector<u8> out(n);
        if (n != 0 && (a == 0 || m.memory().read_bytes(a, out.data(), n).is_err())) out.clear();
        return out;
    }
    /// CRYPT_DATA_BLOB-shaped {DWORD cbData; BYTE* pbData}.
    [[nodiscard]] std::vector<u8> blob(GuestAddr a) const { return bytes(ptr_at(a + ps()), u32_at(a)); }
    [[nodiscard]] std::string cstring(GuestAddr a) const {
        if (a == 0) return {};
        return m.read_ansi_string(a, 512).value_or(std::string{});
    }
    [[nodiscard]] u64 filetime(GuestAddr a) const {
        return static_cast<u64>(u32_at(a)) | (static_cast<u64>(u32_at(a + 4)) << 32);
    }
};

/// The OBJECT IDENTIFIER TLV of the dotted string whose pointer is at `a`
/// (measured, "id_*" rows). In a private key a string that is missing or empty
/// encodes as an empty identifier and a bad one is CRYPT_E_BAD_ENCODE.
[[nodiscard]] Encoded oid_tlv(const Reader& r, GuestAddr a, bool private_key = false) {
    std::string dotted = r.cstring(r.ptr_at(a));
    if (dotted.empty()) {
        if (private_key) return std::vector<u8>{0x06, 0x00};
        return r.fail(crypt32::err::kEInvalidArg);
    }
    while (!private_key && dotted.back() == ' ' && dotted.size() > 1) dotted.pop_back();
    const std::vector<u8> contents = x509::encode_oid(dotted);
    if (contents.empty()) return r.fail(private_key ? kCryptEBadEncode : kCryptEAsn1BadArgs);
    return tlv(0x06, contents);
}

/// CRYPT_ALGORITHM_IDENTIFIER {LPSTR pszObjId; CRYPT_OBJID_BLOB Parameters}:
/// SEQUENCE { OID, parameters }. A NULL (05 00) stands in for absent
/// parameters, except for the algorithms above. A NULL pszObjId is an empty
/// identifier and nothing else, whatever the parameters (measured).
[[nodiscard]] Encoded algorithm_identifier(const Reader& r, GuestAddr a, Use use) {
    if (r.ptr_at(a) == 0) return std::vector<u8>{0x30, 0x02, 0x06, 0x00};
    std::vector<u8> params = r.blob(a + r.ps());
    auto oid = oid_tlv(r, a, use == Use::PrivateKey);
    if (!oid) return std::nullopt;
    if (params.empty()) {
        const std::string name = r.cstring(r.ptr_at(a));
        const auto listed = [&](const auto& list) { return std::find(list.begin(), list.end(), name) != list.end(); };
        const bool without = !name.empty() && ((use == Use::Signature && listed(kSignaturesWithoutNull)) ||
                                               (use == Use::PublicKey && listed(kKeysWithoutNull)));
        if (!without) params = {0x05, 0x00};
    }
    append(*oid, params);
    return tlv(0x30, *oid);
}

/// UTCTime "YYMMDDhhmmssZ" (1950..2049) or, when `general` allows,
/// GeneralizedTime "YYYYMMDDhhmmssZ"; fractions are dropped. A year past 9999
/// has five digits (measured), up to the last FILETIME SystemTime takes.
[[nodiscard]] Encoded encode_time(const Reader& r, u64 filetime, bool general) {
    if (filetime > 0x7FFFFFFFFFFFFFFFull) return r.fail(kCryptEBadEncode);
    const i64 unix_seconds = static_cast<i64>(filetime / 10000000ull) - 11644473600ll;
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
    if (gmtime_r(&t, &tm) == nullptr) return r.fail(kCryptEBadEncode);
    const int year = tm.tm_year + 1900;
    char text[32];
    if (year >= 1950 && year <= 2049) {
        std::snprintf(text, sizeof(text), "%02d%02d%02d%02d%02d%02dZ", year % 100, tm.tm_mon + 1,
                      tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        const std::string s(text);
        return tlv(0x17, std::vector<u8>(s.begin(), s.end()));
    }
    if (!general) return r.fail(kCryptEBadEncode);
    std::snprintf(text, sizeof(text), "%04d%02d%02d%02d%02d%02dZ", year, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    const std::string s(text);
    return tlv(0x18, std::vector<u8>(s.begin(), s.end()));
}

/// CRYPT_BIT_BLOB {DWORD cbData; BYTE* pbData; DWORD cUnusedBits}: whole
/// unused bytes are dropped (measured: bits8), the unused-bit count is the
/// remainder and those bits are written as zeros; `trim` removes trailing zero
/// bits first. More unused bits than there are bits is an error.
[[nodiscard]] Encoded bit_string(const Reader& r, GuestAddr a, bool trim = false, u8 tag = 0x03) {
    std::vector<u8> data = r.bytes(r.ptr_at(a + r.ps()), r.u32_at(a));
    const u32 unused = r.u32_at(a + 2 * r.ps());
    if (!trim && unused > data.size() * 8) return r.fail(kCryptEAsn1Large);
    usize bits = data.size() * 8 > unused ? data.size() * 8 - unused : 0;
    if (trim) {
        while (bits > 0 && (data[(bits - 1) / 8] & (0x80u >> ((bits - 1) % 8))) == 0) --bits;
    }
    data.resize((bits + 7) / 8);
    const usize spare = data.size() * 8 - bits;
    if (spare != 0) data.back() = static_cast<u8>(data.back() & (0xFFu << spare));
    std::vector<u8> contents{static_cast<u8>(spare)};
    append(contents, data);
    return tlv(tag, contents);
}

[[nodiscard]] std::vector<u8> encode_int(u32 v) {
    return tlv(0x02, signed_integer({static_cast<u8>(v >> 24), static_cast<u8>(v >> 16), static_cast<u8>(v >> 8),
                                     static_cast<u8>(v)}));
}

/// CERT_PUBLIC_KEY_INFO {Algorithm; PublicKey}.
[[nodiscard]] Encoded public_key_info(const Reader& r, GuestAddr a) {
    auto body = algorithm_identifier(r, a, Use::PublicKey);
    if (!body) return std::nullopt;
    const auto key = bit_string(r, a + 3 * r.ps());
    if (!key) return std::nullopt;
    append(*body, *key);
    return tlv(0x30, *body);
}

/// {DWORD cExtension; PCERT_EXTENSION rgExtension} at `a`, an extension being
/// {LPSTR pszObjId; BOOL fCritical; CRYPT_OBJID_BLOB Value}: SEQUENCE OF
/// SEQUENCE { OID, critical BOOLEAN DEFAULT FALSE, OCTET STRING }.
[[nodiscard]] Encoded extensions(const Reader& r, GuestAddr a) {
    const u32 count = r.u32_at(a), ps = r.ps();
    const GuestAddr list = r.ptr_at(a + ps);
    std::vector<u8> all;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = list + static_cast<GuestAddr>(i) * 4 * ps;
        auto one = oid_tlv(r, at);
        if (!one) return std::nullopt;
        if (r.u32_at(at + ps) != 0) append(*one, {0x01, 0x01, 0xFF});
        append(*one, tlv(0x04, r.blob(at + 2 * ps)));
        append(all, tlv(0x30, *one));
    }
    return tlv(0x30, all);
}

/// {DWORD cAttr; PCRYPT_ATTRIBUTE rgAttr} at `a`, an attribute being
/// {LPSTR pszObjId; DWORD cValue; PCRYPT_ATTR_BLOB rgValue} with encoded
/// values: [0] IMPLICIT SET OF SEQUENCE { OID, SET OF value }.
[[nodiscard]] Encoded attributes(const Reader& r, GuestAddr a, bool private_key) {
    const u32 count = r.u32_at(a), ps = r.ps();
    const GuestAddr list = r.ptr_at(a + ps);
    std::vector<u8> all;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr at = list + static_cast<GuestAddr>(i) * 3 * ps;
        auto one = oid_tlv(r, at, private_key);
        if (!one) return std::nullopt;
        std::vector<u8> values;
        const u32 n = r.u32_at(at + ps);
        const GuestAddr rg = r.ptr_at(at + 2 * ps);
        for (u32 v = 0; v < n; ++v) append(values, r.blob(rg + static_cast<GuestAddr>(v) * 2 * ps));
        append(*one, tlv(0x31, values));
        append(all, tlv(0x30, *one));
    }
    return tlv(0xA0, all);
}

/// CERT_INFO as TBSCertificate. Names are encoded already; the version is left
/// out when it is 0 (v1), the unique identifiers and extensions when empty.
[[nodiscard]] Encoded certificate_info(const Reader& r, GuestAddr info) {
    const u32 ps = r.ps();
    const GuestAddr times = info + 8 * ps, behind = times + 16;
    std::vector<u8> body;
    if (const u32 version = r.u32_at(info); version != 0) body = tlv(0xA0, encode_int(version));
    std::vector<u8> serial = signed_integer(reversed(r.blob(info + ps)));
    append(body, tlv(0x02, serial));
    const auto signature = algorithm_identifier(r, info + 3 * ps, Use::Signature);
    if (!signature) return std::nullopt;
    append(body, *signature);
    append(body, r.blob(info + 6 * ps));  // Issuer
    auto validity = encode_time(r, r.filetime(times), true);
    if (!validity) return std::nullopt;
    const auto not_after = encode_time(r, r.filetime(times + 8), true);
    if (!not_after) return std::nullopt;
    append(*validity, *not_after);
    append(body, tlv(0x30, *validity));
    append(body, r.blob(behind));  // Subject
    const auto key = public_key_info(r, behind + 2 * ps);
    if (!key) return std::nullopt;
    append(body, *key);
    for (u32 i = 0; i < 2; ++i) {  // IssuerUniqueId [1], SubjectUniqueId [2]
        const GuestAddr at = behind + (8 + 3 * i) * ps;
        if (r.u32_at(at) == 0) continue;
        const auto id = bit_string(r, at, false, static_cast<u8>(0x81 + i));
        if (!id) return std::nullopt;
        append(body, *id);
    }
    if (const GuestAddr at = behind + 14 * ps; r.u32_at(at) != 0) {
        const auto list = extensions(r, at);
        if (!list) return std::nullopt;
        append(body, tlv(0xA3, *list));
    }
    return tlv(0x30, body);
}

/// CRL_INFO as TBSCertList. A NextUpdate of zero is left out.
[[nodiscard]] Encoded crl_info(const Reader& r, GuestAddr info) {
    const u32 ps = r.ps();
    const GuestAddr times = info + 6 * ps, behind = times + 16;
    std::vector<u8> body;
    if (const u32 version = r.u32_at(info); version != 0) body = encode_int(version);
    const auto signature = algorithm_identifier(r, info + ps, Use::Signature);
    if (!signature) return std::nullopt;
    append(body, *signature);
    append(body, r.blob(info + 4 * ps));  // Issuer
    const auto this_update = encode_time(r, r.filetime(times), true);
    if (!this_update) return std::nullopt;
    append(body, *this_update);
    if (const u64 next = r.filetime(times + 8); next != 0) {
        const auto next_update = encode_time(r, next, true);
        if (!next_update) return std::nullopt;
        append(body, *next_update);
    }
    if (const u32 count = r.u32_at(behind); count != 0) {
        // CRL_ENTRY {SerialNumber; RevocationDate; cExtension; rgExtension}
        const GuestAddr list = r.ptr_at(behind + ps);
        std::vector<u8> all;
        for (u32 i = 0; i < count; ++i) {
            const GuestAddr at = list + static_cast<GuestAddr>(i) * (4 * ps + 8);
            std::vector<u8> one = tlv(0x02, signed_integer(reversed(r.blob(at))));
            const auto date = encode_time(r, r.filetime(at + 2 * ps), true);
            if (!date) return std::nullopt;
            append(one, *date);
            if (r.u32_at(at + 2 * ps + 8) != 0) {
                const auto list_of_one = extensions(r, at + 2 * ps + 8);
                if (!list_of_one) return std::nullopt;
                append(one, *list_of_one);
            }
            append(all, tlv(0x30, one));
        }
        append(body, tlv(0x30, all));
    }
    if (r.u32_at(behind + 2 * ps) != 0) {
        const auto list = extensions(r, behind + 2 * ps);
        if (!list) return std::nullopt;
        append(body, tlv(0xA0, *list));
    }
    return tlv(0x30, body);
}

/// CERT_REQUEST_INFO {dwVersion; Subject; SubjectPublicKeyInfo; cAttribute;
/// rgAttribute} as CertificationRequestInfo; version and attributes always.
[[nodiscard]] Encoded request_info(const Reader& r, GuestAddr info) {
    const u32 ps = r.ps();
    std::vector<u8> body = encode_int(r.u32_at(info));
    append(body, r.blob(info + ps));
    const auto key = public_key_info(r, info + 3 * ps);
    if (!key) return std::nullopt;
    append(body, *key);
    const auto list = attributes(r, info + 9 * ps, false);
    if (!list) return std::nullopt;
    append(body, *list);
    return tlv(0x30, body);
}

/// CERT_SIGNED_CONTENT_INFO {ToBeSigned; SignatureAlgorithm; Signature}. The
/// signature is little-endian unless CRYPT_ENCODE_NO_SIGNATURE_BYTE_REVERSAL_
/// FLAG says otherwise, and its cUnusedBits are not looked at.
[[nodiscard]] Encoded signed_content(const Reader& r, GuestAddr info, u32 flags) {
    constexpr u32 kNoReversal = 0x8;
    const u32 ps = r.ps();
    std::vector<u8> body = r.blob(info);
    const auto algorithm = algorithm_identifier(r, info + 2 * ps, Use::Signature);
    if (!algorithm) return std::nullopt;
    append(body, *algorithm);
    std::vector<u8> signature = r.blob(info + 5 * ps);
    if ((flags & kNoReversal) == 0) signature = reversed(std::move(signature));
    signature.insert(signature.begin(), 0);
    append(body, tlv(0x03, signature));
    return tlv(0x30, body);
}

/// RSAPrivateKey (PKCS #1) from its eight integers, big-endian.
[[nodiscard]] std::vector<u8> rsa_private_key(const std::vector<std::vector<u8>>& be) {
    std::vector<u8> body = tlv(0x02, {0x00});  // version
    for (const auto& v : be) append(body, tlv(0x02, unsigned_integer(v)));
    return tlv(0x30, body);
}

enum class Outcome { Ok, Failed, Unknown };

} // namespace

/// One encoder: the DER of `info` for `type`, or the last error to fail with.
static Outcome encode_structure(Marshaler& m, u32 numeric, const std::string& oid, GuestAddr info,
                                u32 flags, std::vector<u8>& out, u32& error) {
    const Reader r{m, m.cpu_is_64bit(), error};
    const u32 ps = r.ps();
    u32 id = numeric;
    if (!oid.empty()) {
        if (oid == "1.2.840.113549.1.9.5") id = 17;        // szOID_RSA_signingTime
        else if (oid == "2.5.29.37") id = 36;              // szOID_ENHANCED_KEY_USAGE
        else return Outcome::Unknown;
    }
    auto fail = [&](u32 e) { error = e; return Outcome::Failed; };
    auto finish = [&](const Encoded& encoded) {
        if (!encoded) return Outcome::Failed;
        out = *encoded;
        return Outcome::Ok;
    };
    switch (id) {
    case 1: return finish(signed_content(r, info, flags));  // X509_CERT
    case 2: return finish(certificate_info(r, info));       // X509_CERT_TO_BE_SIGNED
    case 3: return finish(crl_info(r, info));               // X509_CERT_CRL_TO_BE_SIGNED
    case 4: return finish(request_info(r, info));           // X509_CERT_REQUEST_TO_BE_SIGNED
    case 5: return finish(extensions(r, info));             // X509_EXTENSIONS
    case 25:  // X509_OCTET_STRING: CRYPT_DATA_BLOB
        out = tlv(0x04, r.blob(info));
        return Outcome::Ok;
    case 26:  // X509_BITS
    case 51:  // X509_BITS_WITHOUT_TRAILING_ZEROES
        return finish(bit_string(r, info, id == 51));
    case 27:  // X509_INTEGER: int
    case 29: {  // X509_ENUMERATED: int
        const u32 v = r.u32_at(info);
        out = tlv(id == 27 ? 0x02 : 0x0A,
                  signed_integer({static_cast<u8>(v >> 24), static_cast<u8>(v >> 16),
                                  static_cast<u8>(v >> 8), static_cast<u8>(v)}));
        return Outcome::Ok;
    }
    case 28: {  // X509_MULTI_BYTE_INTEGER: little-endian two's complement
        out = tlv(0x02, signed_integer(reversed(r.blob(info))));
        return Outcome::Ok;
    }
    case 38: {  // X509_MULTI_BYTE_UINT: little-endian unsigned
        const std::vector<u8> le = r.blob(info);
        out = tlv(0x02, le.empty() ? std::vector<u8>{} : unsigned_integer(reversed(le)));
        return Outcome::Ok;
    }
    case 17:  // PKCS_UTC_TIME: FILETIME
    case 30:  // X509_CHOICE_OF_TIME: FILETIME
        return finish(encode_time(r, r.filetime(info), id == 30));
    case 36: {  // X509_ENHANCED_KEY_USAGE: CERT_ENHKEY_USAGE
        const u32 count = r.u32_at(info);
        const GuestAddr list = r.ptr_at(info + ps);
        std::vector<u8> body;
        for (u32 i = 0; i < count; ++i) {
            const auto o = oid_tlv(r, list + static_cast<GuestAddr>(i) * ps);
            if (!o) return Outcome::Failed;
            append(body, *o);
        }
        out = tlv(0x30, body);
        return Outcome::Ok;
    }
    case 73: return finish(oid_tlv(r, info));                          // X509_OBJECT_IDENTIFIER: LPSTR*
    case 74: return finish(algorithm_identifier(r, info, Use::Plain));  // X509_ALGORITHM_IDENTIFIER
    case 8: return finish(public_key_info(r, info));                    // X509_PUBLIC_KEY_INFO
    case 19:    // RSA_CSP_PUBLICKEYBLOB: PUBLICKEYSTRUC + RSAPUBKEY + modulus
    case 43: {  // PKCS_RSA_PRIVATE_KEY: PRIVATEKEYBLOB
        // RSAPUBKEY {magic; bitlen; pubexp}; the modulus and private
        // exponent are bitlen / 8 bytes, the five CRT values
        // (bitlen + 15) / 16 bytes each, all little-endian (measured with a
        // 12-bit key: one modulus byte, one byte per CRT value).
        const u32 bitlen = r.u32_at(info + 12);
        const u32 exponent = r.u32_at(info + 16);
        const u32 mod_len = bitlen / 8, half = (bitlen + 15) / 16;
        GuestAddr at = info + 20;
        auto take = [&](u32 n) { std::vector<u8> v = reversed(r.bytes(at, n)); at += n; return v; };
        const std::vector<u8> e{static_cast<u8>(exponent >> 24), static_cast<u8>(exponent >> 16),
                                static_cast<u8>(exponent >> 8), static_cast<u8>(exponent)};
        const std::vector<u8> n = take(mod_len);
        if (id == 19) {
            std::vector<u8> body = tlv(0x02, unsigned_integer(n));
            append(body, tlv(0x02, unsigned_integer(e)));
            out = tlv(0x30, body);
            return Outcome::Ok;
        }
        const std::vector<u8> p = take(half), q = take(half), dp = take(half), dq = take(half),
                              qinv = take(half), d = take(mod_len);
        out = rsa_private_key({n, e, d, p, q, dp, dq, qinv});
        return Outcome::Ok;
    }
    case 72:    // CNG_RSA_PUBLIC_KEY_BLOB: BCRYPT_RSAKEY_BLOB + e + n (big-endian)
    case 83: {  // CNG_RSA_PRIVATE_KEY_BLOB: BCRYPT_RSAFULLPRIVATE_BLOB only
        constexpr u32 kRsa1 = 0x31415352u, kRsa3 = 0x33415352u;
        const u32 magic = r.u32_at(info);
        const u32 cb_exp = r.u32_at(info + 8), cb_mod = r.u32_at(info + 12);
        const u32 cb_p = r.u32_at(info + 16), cb_q = r.u32_at(info + 20);
        // Measured: a public or plain private blob given to the private
        // encoder is E_INVALIDARG.
        if (id == 83 && magic != kRsa3) return fail(crypt32::err::kEInvalidArg);
        if (id == 72 && magic != kRsa1 && magic != kRsa3 && magic != 0x32415352u) {
            return fail(crypt32::err::kEInvalidArg);
        }
        GuestAddr at = info + 24;
        auto take = [&](u32 n) { std::vector<u8> v = r.bytes(at, n); at += n; return v; };
        const std::vector<u8> e = take(cb_exp), n = take(cb_mod);
        if (id == 72) {
            std::vector<u8> body = tlv(0x02, unsigned_integer(n));
            append(body, tlv(0x02, unsigned_integer(e)));
            out = tlv(0x30, body);
            return Outcome::Ok;
        }
        const std::vector<u8> p = take(cb_p), q = take(cb_q), dp = take(cb_p), dq = take(cb_q),
                              qinv = take(cb_p), d = take(cb_mod);
        out = rsa_private_key({n, e, d, p, q, dp, dq, qinv});
        return Outcome::Ok;
    }
    case 44: {  // PKCS_PRIVATE_KEY_INFO: CRYPT_PRIVATE_KEY_INFO
        // {DWORD Version; CRYPT_ALGORITHM_IDENTIFIER Algorithm;
        //  CRYPT_DER_BLOB PrivateKey; PCRYPT_ATTRIBUTES pAttributes}
        const u32 version = r.u32_at(info);
        const GuestAddr alg = info + ps;
        const GuestAddr key = alg + 3 * ps;
        const GuestAddr attrs = r.ptr_at(key + 2 * ps);
        const auto a = algorithm_identifier(r, alg, Use::PrivateKey);
        if (!a) return Outcome::Failed;
        std::vector<u8> body = encode_int(version);
        append(body, *a);
        append(body, tlv(0x04, r.blob(key)));
        if (attrs != 0) {
            const auto list = attributes(r, attrs, true);
            if (!list) return Outcome::Failed;
            append(body, *list);
        }
        out = tlv(0x30, body);
        return Outcome::Ok;
    }
    default:
        return Outcome::Unknown;
    }
}

u32 Crypt32Manager::crypt_encode_object_core(Marshaler& m, u32 encoding, GuestAddr struct_type,
                                             GuestAddr info, u32 flags, GuestAddr encode_para,
                                             GuestAddr out, GuestAddr size_ptr) {
    constexpr u32 X509_ASN_ENCODING = 0x00000001;
    constexpr u32 PKCS_7_ASN_ENCODING = 0x00010000;
    constexpr u32 CRYPT_ENCODE_ALLOC_FLAG = 0x8000;
    auto fail = [&](u32 error) {
        if (size_ptr != 0) (void)m.write_u32(size_ptr, 0);
        // The pointer the alloc flag would have returned ("alloc_bad" row).
        if ((flags & CRYPT_ENCODE_ALLOC_FLAG) != 0 && out != 0) (void)m.write_ptr(out, 0);
        set_last_error(error);
        return 0u;
    };
    if (size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    // Measured: neither encoding bit is ERROR_FILE_NOT_FOUND (no function).
    if ((encoding & (X509_ASN_ENCODING | PKCS_7_ASN_ENCODING)) == 0) {
        return fail(error_codes::ERROR_FILE_NOT_FOUND);
    }
    u32 numeric = 0;
    std::string oid;
    if ((struct_type >> 16) == 0) {
        numeric = static_cast<u32>(struct_type);
    } else {
        oid = m.read_ansi_string(struct_type, 128).value_or(std::string{});
    }
    std::vector<u8> der;
    u32 error = 0;
    switch (encode_structure(m, numeric, oid, info, flags, der, error)) {
    case Outcome::Ok: break;
    case Outcome::Failed: return fail(error);
    case Outcome::Unknown: {
        const std::string detail = "lpszStructType " + (oid.empty() ? "#" + std::to_string(numeric) : oid);
        crypt32::report_unimplemented("crypt32!CryptEncodeObject", detail.c_str());
        return fail(error_codes::ERROR_FILE_NOT_FOUND);
    }
    }
    const u32 size = static_cast<u32>(der.size());
    if ((flags & CRYPT_ENCODE_ALLOC_FLAG) != 0) {
        if (out == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        // CRYPT_ENCODE_PARA {cbSize, pfnAlloc, pfnFree}: a member cbSize does
        // not cover, and a NULL one, mean LocalAlloc (measured "para" rows).
        const u32 width = m.cpu_is_64bit() ? 8u : 4u;
        GuestAddr caller_alloc = 0;
        if (encode_para != 0 && m.read_u32(encode_para).value_or(0) >= 2 * width) {
            caller_alloc = static_cast<GuestAddr>(m.read_ptr(encode_para + width).value_or(0));
        }
        if (caller_alloc != 0 && !m_guest_caller) {
            crypt32::report_unimplemented("crypt32!CryptEncodeObjectEx", "pfnAlloc without a guest caller");
            return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        }
        GuestAddr block = 0;
        if (caller_alloc != 0) {
            // LPVOID pfnAlloc(size_t): its NULL fails the call with the last
            // error the function itself left, the size already returned.
            const u64 wanted = size;
            block = static_cast<GuestAddr>(m_guest_caller(caller_alloc, &wanted, 1));
            if (width == 4) block &= 0xFFFFFFFFu;
            (void)m.write_u32(size_ptr, size);
            if (block == 0) {
                (void)m.write_ptr(out, 0);
                return 0;
            }
        } else {
            block = alloc_guest(size);
            if (block == 0) return fail(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        }
        (void)m.memory().write_bytes(block, der.data(), size);
        (void)m.write_ptr(out, block);
        (void)m.write_u32(size_ptr, size);
        set_last_error(0);
        return 1;
    }
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    (void)m.write_u32(size_ptr, size);
    if (out == 0) {
        set_last_error(0);
        return 1;
    }
    if (capacity < size) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        return 0;
    }
    if (m.memory().write_bytes(out, der.data(), size).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        return 0;
    }
    set_last_error(0);
    return 1;
}

// BOOL CryptEncodeObjectEx(DWORD dwCertEncodingType, LPCSTR lpszStructType,
//     const void* pvStructInfo, DWORD dwFlags, PCRYPT_ENCODE_PARA pEncodePara,
//     void* pvEncoded, DWORD* pcbEncoded) -- stdcall 28. With
// CRYPT_ENCODE_ALLOC_FLAG *pvEncoded receives a LocalAlloc block freed with
// LocalFree, or what pEncodePara's pfnAlloc returned.
u32 Crypt32Manager::crypt_encode_object_ex(Marshaler& m) {
    return crypt_encode_object_core(m, m.arg32(0), m.arg_ptr(1), m.arg_ptr(2), m.arg32(3),
                                    m.arg_ptr(4), m.arg_ptr(5), m.arg_ptr(6));
}

// BOOL CryptEncodeObject(DWORD dwCertEncodingType, LPCSTR lpszStructType,
//     const void* pvStructInfo, BYTE* pbEncoded, DWORD* pcbEncoded) --
// stdcall 20. Measured: a NULL pbEncoded is a size query (TRUE, last error
// 0); a short buffer is ERROR_MORE_DATA with the size needed; success sets
// the last error to 0 and the size written; a failure zeroes *pcbEncoded.
u32 Crypt32Manager::crypt_encode_object(Marshaler& m) {
    return crypt_encode_object_core(m, m.arg32(0), m.arg_ptr(1), m.arg_ptr(2), 0, 0, m.arg_ptr(3),
                                    m.arg_ptr(4));
}

} // namespace vitreo::winapi::crypt32
