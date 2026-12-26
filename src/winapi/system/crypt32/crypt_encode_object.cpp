// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_encode_object.cpp
/// @brief CryptEncodeObject and CryptEncodeObjectEx.
///
/// Contract: Learn wincrypt!CryptEncodeObject / CryptEncodeObjectEx and the
/// structures of each lpszStructType; every output byte, size and error
/// below was measured on Windows 11 by tools/oracle_probe/
/// wine_staples_crypt_probe.c (tests/oracle_data/wine_staples_crypt_probe
/// {32,64}.expected, enc_* / encex_* rows; x86 = x64).
///
/// Implemented structure types: X509_PUBLIC_KEY_INFO, PKCS_UTC_TIME,
/// RSA_CSP_PUBLICKEYBLOB, X509_OCTET_STRING, X509_BITS, X509_INTEGER,
/// X509_MULTI_BYTE_INTEGER, X509_ENUMERATED, X509_CHOICE_OF_TIME,
/// X509_ENHANCED_KEY_USAGE, X509_MULTI_BYTE_UINT, PKCS_RSA_PRIVATE_KEY,
/// PKCS_PRIVATE_KEY_INFO, X509_BITS_WITHOUT_TRAILING_ZEROES,
/// CNG_RSA_PUBLIC_KEY_BLOB, X509_OBJECT_IDENTIFIER,
/// X509_ALGORITHM_IDENTIFIER, CNG_RSA_PRIVATE_KEY_BLOB, and the OIDs
/// szOID_RSA_signingTime and szOID_ENHANCED_KEY_USAGE. Any other type fails
/// with ERROR_FILE_NOT_FOUND (Learn: no encoding function for the type) and
/// one UNIMPLEMENTED line.

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "x509_parse.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kCryptEBadEncode = 0x80092002u;
constexpr u32 kCryptEAsn1BadArgs = 0x80093109u;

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

/// The OBJECT IDENTIFIER TLV of a dotted string; nullopt when it is not one
/// (measured: "abc" and a first arc of 3 are CRYPT_E_ASN1_BADARGS).
[[nodiscard]] std::optional<std::vector<u8>> oid_tlv(const std::string& dotted) {
    const std::vector<u8> contents = x509::encode_oid(dotted);
    if (contents.empty()) return std::nullopt;
    return tlv(0x06, contents);
}

/// Reads the guest structures the encoders take.
struct Reader {
    Marshaler& m;
    bool is64;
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
};

/// CRYPT_ALGORITHM_IDENTIFIER {LPSTR pszObjId; CRYPT_OBJID_BLOB Parameters}:
/// SEQUENCE { OID, parameters }, a NULL (05 00) standing in for absent
/// parameters (measured: alg_noparam, spki_noparam, pkcs8_noparam).
[[nodiscard]] std::optional<std::vector<u8>> algorithm_identifier(const Reader& r, GuestAddr a) {
    auto oid = oid_tlv(r.cstring(r.ptr_at(a)));
    if (!oid) return std::nullopt;
    std::vector<u8> params = r.blob(a + r.ps());
    if (params.empty()) params = {0x05, 0x00};
    append(*oid, params);
    return tlv(0x30, *oid);
}

/// UTCTime "YYMMDDhhmmssZ" (1950..2049) or, when `general` allows,
/// GeneralizedTime "YYYYMMDDhhmmssZ"; fractions are dropped.
[[nodiscard]] std::optional<std::vector<u8>> encode_time(u64 filetime, bool general) {
    const i64 unix_seconds = static_cast<i64>(filetime / 10000000ull) - 11644473600ll;
    const std::time_t t = static_cast<std::time_t>(unix_seconds);
    std::tm tm{};
    if (gmtime_r(&t, &tm) == nullptr) return std::nullopt;
    const int year = tm.tm_year + 1900;
    char text[32];
    if (year >= 1950 && year <= 2049) {
        std::snprintf(text, sizeof(text), "%02d%02d%02d%02d%02d%02dZ", year % 100, tm.tm_mon + 1,
                      tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        const std::string s(text);
        return tlv(0x17, std::vector<u8>(s.begin(), s.end()));
    }
    if (!general || year < 0 || year > 9999) return std::nullopt;
    std::snprintf(text, sizeof(text), "%04d%02d%02d%02d%02d%02dZ", year, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    const std::string s(text);
    return tlv(0x18, std::vector<u8>(s.begin(), s.end()));
}

/// CRYPT_BIT_BLOB {DWORD cbData; BYTE* pbData; DWORD cUnusedBits}: whole
/// unused bytes are dropped (measured: bits8), the unused-bit count is the
/// remainder; `trim` removes trailing zero bits first.
[[nodiscard]] std::vector<u8> bit_string(const Reader& r, GuestAddr a, bool trim) {
    std::vector<u8> data = r.bytes(r.ptr_at(a + r.ps()), r.u32_at(a));
    u32 unused = r.u32_at(a + 2 * r.ps());
    usize bits = data.size() * 8 > unused ? data.size() * 8 - unused : 0;
    if (trim) {
        while (bits > 0 && (data[(bits - 1) / 8] & (0x80u >> ((bits - 1) % 8))) == 0) --bits;
    }
    data.resize((bits + 7) / 8);
    std::vector<u8> contents{static_cast<u8>(data.size() * 8 - bits)};
    append(contents, data);
    return tlv(0x03, contents);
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
                                std::vector<u8>& out, u32& error) {
    const Reader r{m, m.cpu_is_64bit()};
    const u32 ps = r.ps();
    u32 id = numeric;
    if (!oid.empty()) {
        if (oid == "1.2.840.113549.1.9.5") id = 17;        // szOID_RSA_signingTime
        else if (oid == "2.5.29.37") id = 36;              // szOID_ENHANCED_KEY_USAGE
        else return Outcome::Unknown;
    }
    auto fail = [&](u32 e) { error = e; return Outcome::Failed; };
    switch (id) {
    case 25:  // X509_OCTET_STRING: CRYPT_DATA_BLOB
        out = tlv(0x04, r.blob(info));
        return Outcome::Ok;
    case 26:  // X509_BITS
    case 51:  // X509_BITS_WITHOUT_TRAILING_ZEROES
        out = bit_string(r, info, id == 51);
        return Outcome::Ok;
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
    case 30: {  // X509_CHOICE_OF_TIME: FILETIME
        const u64 ft = static_cast<u64>(r.u32_at(info)) | (static_cast<u64>(r.u32_at(info + 4)) << 32);
        auto t = encode_time(ft, id == 30);
        if (!t) return fail(kCryptEBadEncode);
        out = *t;
        return Outcome::Ok;
    }
    case 36: {  // X509_ENHANCED_KEY_USAGE: CERT_ENHKEY_USAGE
        const u32 count = r.u32_at(info);
        const GuestAddr list = r.ptr_at(info + ps);
        std::vector<u8> body;
        for (u32 i = 0; i < count; ++i) {
            auto o = oid_tlv(r.cstring(r.ptr_at(list + i * ps)));
            if (!o) return fail(kCryptEAsn1BadArgs);
            append(body, *o);
        }
        out = tlv(0x30, body);
        return Outcome::Ok;
    }
    case 73: {  // X509_OBJECT_IDENTIFIER: LPSTR*
        auto o = oid_tlv(r.cstring(r.ptr_at(info)));
        if (!o) return fail(kCryptEAsn1BadArgs);
        out = *o;
        return Outcome::Ok;
    }
    case 74: {  // X509_ALGORITHM_IDENTIFIER
        auto a = algorithm_identifier(r, info);
        if (!a) return fail(kCryptEAsn1BadArgs);
        out = *a;
        return Outcome::Ok;
    }
    case 8: {  // X509_PUBLIC_KEY_INFO: CERT_PUBLIC_KEY_INFO {Algorithm; PublicKey}
        auto a = algorithm_identifier(r, info);
        if (!a) return fail(kCryptEAsn1BadArgs);
        std::vector<u8> body = *a;
        append(body, bit_string(r, info + ps + 2 * ps, false));
        out = tlv(0x30, body);
        return Outcome::Ok;
    }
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
        auto a = algorithm_identifier(r, alg);
        if (!a) return fail(kCryptEAsn1BadArgs);
        std::vector<u8> body = tlv(0x02, signed_integer({static_cast<u8>(version >> 24),
                                                         static_cast<u8>(version >> 16),
                                                         static_cast<u8>(version >> 8),
                                                         static_cast<u8>(version)}));
        append(body, *a);
        append(body, tlv(0x04, r.blob(key)));
        if (attrs != 0) {
            // [0] IMPLICIT SET OF Attribute: CRYPT_ATTRIBUTES {cAttr; rgAttr},
            // CRYPT_ATTRIBUTE {pszObjId; cValue; rgValue (encoded values)}.
            std::vector<u8> set;
            const u32 count = r.u32_at(attrs);
            const GuestAddr list = r.ptr_at(attrs + ps);
            for (u32 i = 0; i < count; ++i) {
                const GuestAddr at = list + i * 3 * ps;
                auto o = oid_tlv(r.cstring(r.ptr_at(at)));
                if (!o) return fail(kCryptEAsn1BadArgs);
                std::vector<u8> values;
                const u32 n = r.u32_at(at + ps);
                const GuestAddr rg = r.ptr_at(at + 2 * ps);
                for (u32 v = 0; v < n; ++v) append(values, r.blob(rg + v * 2 * ps));
                std::vector<u8> attr = *o;
                append(attr, tlv(0x31, values));
                append(set, tlv(0x30, attr));
            }
            append(body, tlv(0xA0, set));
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
    switch (encode_structure(m, numeric, oid, info, der, error)) {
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
        // CRYPT_ENCODE_PARA's pfnAlloc would be a guest callback.
        if (encode_para != 0 && m.read_ptr(encode_para + (m.cpu_is_64bit() ? 8u : 4u)).value_or(0) != 0) {
            crypt32::report_unimplemented("crypt32!CryptEncodeObjectEx", "CRYPT_ENCODE_PARA pfnAlloc");
            return fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        }
        if (out == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        const GuestAddr block = alloc_guest(size);
        if (block == 0) return fail(error_codes::ERROR_NOT_ENOUGH_MEMORY);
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
//     void* pvEncoded, DWORD* pcbEncoded) -- stdcall 28. Measured: flags
// other than CRYPT_ENCODE_ALLOC_FLAG (0x1 tried) change nothing; with the
// alloc flag *pvEncoded receives a LocalAlloc block freed with LocalFree.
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
