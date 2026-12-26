// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypt_object_encoding.cpp
/// @brief CRYPT32.dll ASN.1 object encoding: CryptEncodeObjectEx, CryptDecodeObject
/// and CryptDecodeObjectEx.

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

// CryptEncodeObject / CryptEncodeObjectEx: crypt_encode_object.cpp.

// BOOL CryptDecodeObjectEx(DWORD dwCertEncodingType, LPCSTR lpszStructType,
//     const BYTE* pbEncoded, DWORD cbEncoded, DWORD dwFlags,
//     PCRYPT_DECODE_PARA pDecodePara, void* pvStructInfo, DWORD* pcbStructInfo)
// Microsoft Learn (wincrypt!CryptDecodeObjectEx). Implemented structure
// types: X509_ALTERNATE_NAME (12) / szOID_SUBJECT_ALT_NAME(2) /
// szOID_ISSUER_ALT_NAME(2), and X509_ENHANCED_KEY_USAGE (36) /
// szOID_ENHANCED_KEY_USAGE. Layout measured by crypt_misc_probe on Windows:
// the struct area and every out-of-line item are rounded to 8 bytes (x64
// CERT_ALT_NAME_INFO for 5 entries = 0xe8, x86 = 0xa8); every success,
// including the size query, sets last error 0; a short buffer reports
// ERROR_MORE_DATA with the needed size; a non-SEQUENCE is
// CRYPT_E_ASN1_BADTAG.
namespace {

/// PKCS_UTC_TIME / szOID_RSA_signingTime: a DER UTCTime -> FILETIME (UTC).
/// Measured (crypt_signer_trio_probe "time" rows): "YYMMDDhhmm[ss]" then 'Z'
/// or a "+hhmm"/"-hhmm" offset that is added to (or subtracted from) the
/// time as written, its hours read in decimal and its minutes -- as Windows
/// reads them -- in base 16 ("+0030" adds 0x30 = 48 minutes); YY below 50 is
/// 20YY. Content that ends before 'Z' or an offset (or a TLV longer than the
/// data) is CRYPT_E_ASN1_EOD; a date or time out of range is
/// CRYPT_E_BAD_ENCODE; bytes after the TLV are ignored. A non-digit where a
/// digit belongs was not measured and is reported as CRYPT_E_ASN1_CORRUPT.
u32 decode_utc_time(const std::vector<u8>& der, u64& out) {
    if (der.size() < 2) return x509::kCryptEAsn1Eod;
    const usize len = der[1];
    if (len >= 0x80 || 2 + len > der.size()) return x509::kCryptEAsn1Eod;
    const u8* t = der.data() + 2;
    usize at = 0;
    auto two = [&](int& v, int base) -> u32 {
        if (at + 2 > len) return x509::kCryptEAsn1Eod;
        if (t[at] < '0' || t[at] > '9' || t[at + 1] < '0' || t[at + 1] > '9') return x509::kCryptEAsn1Corrupt;
        v = (t[at] - '0') * base + (t[at + 1] - '0');
        at += 2;
        return 0;
    };
    int yy = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    for (int* f : {&yy, &month, &day, &hour, &minute})
        if (const u32 e = two(*f, 10)) return e;
    if (at < len && t[at] >= '0' && t[at] <= '9') {
        if (const u32 e = two(second, 10)) return e;
    }
    if (at >= len) return x509::kCryptEAsn1Eod;
    i64 offset_minutes = 0;
    if (t[at] == 'Z') {
        ++at;
    } else if (t[at] == '+' || t[at] == '-') {
        const bool minus = t[at] == '-';
        ++at;
        int oh = 0, om = 0;
        if (const u32 e = two(oh, 10)) return e;
        if (const u32 e = two(om, 16)) return e;
        offset_minutes = (minus ? -1 : 1) * (static_cast<i64>(oh) * 60 + om);
    } else {
        return x509::kCryptEAsn1Corrupt;
    }
    const int year = yy < 50 ? 2000 + yy : 1900 + yy;
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (month < 1 || month > 12 || day < 1 ||
        day > kDays[month - 1] + ((month == 2 && leap) ? 1 : 0) || hour > 23 || minute > 59 || second > 59) {
        return x509::kCryptEBadEncode;
    }
    // Days from 1601-01-01 to the date (proleptic Gregorian).
    auto days_from_civil = [](i64 y, i64 m, i64 d) {
        y -= m <= 2;
        const i64 era = (y >= 0 ? y : y - 399) / 400;
        const i64 yoe = y - era * 400;
        const i64 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
        const i64 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + doe;
    };
    const i64 days = days_from_civil(year, month, day) - days_from_civil(1601, 1, 1);
    const i64 seconds = days * 86400 + hour * 3600 + minute * 60 + second + offset_minutes * 60;
    out = static_cast<u64>(seconds) * 10000000ULL;
    return 0;
}

} // namespace

u32 Crypt32Manager::crypt_decode_object_ex(Marshaler& m) {
    return crypt_decode_object_core(m, m.arg32(0), m.arg_ptr(1), m.arg_ptr(2), m.arg32(3),
                                    m.arg32(4), m.arg_ptr(5), m.arg_ptr(6), m.arg_ptr(7));
}

// BOOL CryptDecodeObject(dwCertEncodingType, lpszStructType, pbEncoded,
//     cbEncoded, dwFlags, pvStructInfo, pcbStructInfo)
// https://learn.microsoft.com/en-us/windows/win32/api/wincrypt/nf-wincrypt-cryptdecodeobject
// Measured (crypt_signer_trio_probe "dec"/"decex" rows, both bitnesses): every
// result, size, last error and output equals CryptDecodeObjectEx with a NULL
// pDecodePara on the same arguments -- including CRYPT_DECODE_ALLOC_FLAG,
// which makes pvStructInfo receive the allocated pointer.
u32 Crypt32Manager::crypt_decode_object(Marshaler& m) {
    return crypt_decode_object_core(m, m.arg32(0), m.arg_ptr(1), m.arg_ptr(2), m.arg32(3),
                                    m.arg32(4), 0, m.arg_ptr(5), m.arg_ptr(6));
}

// Measured (crypt_signer_trio_probe "dec"/"decex" rows): every failure but
// ERROR_MORE_DATA leaves *pcbStructInfo 0.
u32 Crypt32Manager::crypt_decode_object_core(Marshaler& m, u32 encoding, GuestAddr struct_type,
                                             GuestAddr encoded, u32 encoded_len, u32 flags,
                                             GuestAddr decode_para, GuestAddr struct_info,
                                             GuestAddr size_ptr) {
    const u32 ok = crypt_decode_object_body(m, encoding, struct_type, encoded, encoded_len, flags,
                                            decode_para, struct_info, size_ptr);
    auto* cpu = m.cpu();
    const bool faulted = cpu != nullptr && cpu->pending_raise.active;
    if (ok == 0 && size_ptr != 0 && !faulted && get_last_error() != error_codes::ERROR_MORE_DATA) {
        (void)m.write_u32(size_ptr, 0);
    }
    return ok;
}

u32 Crypt32Manager::crypt_decode_object_body(Marshaler& m, u32 encoding, GuestAddr struct_type,
                                             GuestAddr encoded, u32 encoded_len, u32 flags,
                                             GuestAddr decode_para, GuestAddr struct_info,
                                             GuestAddr size_ptr) {
    constexpr u32 X509_ASN_ENCODING = 0x00000001;
    constexpr u32 PKCS_7_ASN_ENCODING = 0x00010000;
    constexpr u32 CRYPT_DECODE_ALLOC_FLAG = 0x8000;
    constexpr u32 CRYPT_DECODE_NOCOPY_FLAG = 1;
    constexpr u32 kAlternateName = 12;      // X509_ALTERNATE_NAME
    constexpr u32 kEnhancedKeyUsage = 36;   // X509_ENHANCED_KEY_USAGE
    constexpr u32 kPkcs7SignerInfo = 500;   // PKCS7_SIGNER_INFO
    constexpr u32 kPkcsUtcTime = 17;        // PKCS_UTC_TIME

    if (size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return 0;
    }
    if ((encoding & (X509_ASN_ENCODING | PKCS_7_ASN_ENCODING)) == 0) {
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        return 0;
    }

    enum class Kind { None, AltName, Eku, SignerInfo, UtcTime, IndirectData };
    Kind kind = Kind::None;
    std::string type_name;
    if ((struct_type >> 16) == 0) {
        const u32 id = static_cast<u32>(struct_type);
        if (id == kAlternateName) kind = Kind::AltName;
        else if (id == kEnhancedKeyUsage) kind = Kind::Eku;
        else if (id == kPkcs7SignerInfo) kind = Kind::SignerInfo;
        else if (id == kPkcsUtcTime) kind = Kind::UtcTime;
        type_name = "#" + std::to_string(id);
    } else {
        auto oid = m.read_ansi_string(struct_type, 128);
        if (oid.is_ok()) {
            type_name = oid.value();
            if (type_name == "2.5.29.17" || type_name == "2.5.29.18" ||
                type_name == "2.5.29.7" || type_name == "2.5.29.8") {
                kind = Kind::AltName;
            } else if (type_name == "2.5.29.37") {
                kind = Kind::Eku;
            } else if (type_name == "1.2.840.113549.1.9.5") {  // szOID_RSA_signingTime
                kind = Kind::UtcTime;
            } else if (type_name == x509::kSpcIndirectDataOid) {
                kind = Kind::IndirectData;
            }
        }
    }
    if (kind == Kind::None) {
        const std::string detail = "lpszStructType " + type_name;
        crypt32::report_unimplemented("CryptDecodeObjectEx", detail.c_str());
        set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        return 0;
    }
    if ((flags & CRYPT_DECODE_ALLOC_FLAG) != 0 && decode_para != 0) {
        crypt32::report_unimplemented("CryptDecodeObjectEx",
                                      "CRYPT_DECODE_PARA pfnAlloc/pfnFree");
        set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
        return 0;
    }

    std::vector<u8> bytes(encoded_len);
    if (encoded_len != 0 &&
        m.memory().read_bytes(encoded, bytes.data(), encoded_len).is_err()) {
        crypt32::raise_access_violation(m, encoded, false);
        return 0;
    }
    // Outer SEQUENCE: tag then a length that fits the input.
    if (bytes.empty()) {
        set_last_error(x509::kCryptEAsn1Eod);
        return 0;
    }
    if (bytes[0] != (kind == Kind::UtcTime ? 0x17 : 0x30)) {
        set_last_error(x509::kCryptEAsn1BadTag);
        return 0;
    }
    if (kind == Kind::AltName) {
        // Every GeneralName must be a context-specific [0]..[8] TLV that
        // fits inside the SEQUENCE.
        const auto tlv_length = [&](usize at, usize& header, usize& length) {
            if (at + 2 > bytes.size()) return false;
            const u8 first = bytes[at + 1];
            if (first < 0x80) { header = 2; length = first; }
            else {
                const usize n = first & 0x7f;
                if (n == 0 || n > 4 || at + 2 + n > bytes.size()) return false;
                length = 0;
                for (usize k = 0; k < n; ++k) length = (length << 8) | bytes[at + 2 + k];
                header = 2 + n;
            }
            return at + header + length <= bytes.size();
        };
        usize header = 0, length = 0;
        if (!tlv_length(0, header, length)) {
            set_last_error(x509::kCryptEAsn1Eod);
            return 0;
        }
        for (usize at = header; at < header + length;) {
            usize h = 0, l = 0;
            if (!tlv_length(at, h, l) || at + h + l > header + length) {
                set_last_error(x509::kCryptEAsn1Eod);
                return 0;
            }
            if ((bytes[at] & 0xc0) != 0x80 || (bytes[at] & 0x1f) > 8) {
                set_last_error(x509::kCryptEAsn1BadTag);
                return 0;
            }
            at += h + l;
        }
    }

    crypt32::GuestBlock block(m.cpu_is_64bit());
    const bool is64 = block.is64();
    const u32 ps = block.pointer_size();
    if (kind == Kind::IndirectData) {
        x509::IndirectData data;
        if (const u32 error = x509::decode_indirect_data(bytes, data)) {
            set_last_error(error);
            return 0;
        }
        // SDK layout: two {OID, BLOB} fields, then a digest BLOB.
        // Windows pads each auxiliary allocation to eight bytes in both ABIs.
        const u32 header = block.reserve(8 * ps);
        const auto put_blob = [&](u32 offset, std::span<const u8> value) {
            block.put_u32(offset, static_cast<u32>(value.size()));
            if (value.empty()) return;
            if ((flags & CRYPT_DECODE_NOCOPY_FLAG) != 0) {
                block.put_value(offset + ps,
                    encoded + static_cast<u64>(value.data() - bytes.data()));
            } else {
                block.put_ptr(offset + ps, block.add_bytes(value, 8));
            }
        };
        block.put_ptr(header, block.add_cstring(data.attribute_oid, 8));
        put_blob(header + ps, data.attribute_value);
        block.put_ptr(header + 3 * ps, block.add_cstring(data.digest_oid, 8));
        put_blob(header + 4 * ps, data.digest_parameters);
        put_blob(header + 6 * ps, data.digest);
    } else if (kind == Kind::UtcTime) {
        u64 filetime = 0;
        if (const u32 error = decode_utc_time(bytes, filetime); error != 0) {
            set_last_error(error);
            return 0;
        }
        const u32 ft = block.reserve(8);
        block.put_u32(ft, static_cast<u32>(filetime));
        block.put_u32(ft + 4, static_cast<u32>(filetime >> 32));
    } else if (kind == Kind::SignerInfo) {
        // PKCS7_SIGNER_INFO -> CMSG_SIGNER_INFO, laid out exactly as
        // CryptMsgGetParam(CMSG_SIGNER_INFO_PARAM) lays out the same signer
        // (crypt_signer_trio_probe "siparam"/"si" rows: equal sizes). Bad
        // input (the "sibad" rows): an outer length past the data or an empty
        // SEQUENCE is CRYPT_E_ASN1_EOD, any other malformed SignerInfo
        // CRYPT_E_ASN1_CORRUPT.
        usize length = 0, header = 0;
        bool fits = bytes.size() >= 2;
        if (fits) {
            const u8 first = bytes[1];
            if (first < 0x80) {
                header = 2;
                length = first;
            } else {
                const usize n = first & 0x7f;
                fits = n != 0 && n <= 4 && 2 + n <= bytes.size();
                for (usize k = 0; fits && k < n; ++k) length = (length << 8) | bytes[2 + k];
                header = 2 + n;
            }
            fits = fits && header + length <= bytes.size();
        }
        if (!fits || length == 0) {
            set_last_error(x509::kCryptEAsn1Eod);
            return 0;
        }
        auto signer = authenticode::parse_signer_info(std::span<const u8>(bytes).first(header + length));
        if (signer.is_err()) {
            set_last_error(x509::kCryptEAsn1Corrupt);
            return 0;
        }
        (void)crypt32::put_cmsg_signer_info(block, signer.value());
    } else if (kind == Kind::AltName) {
        const auto names = x509::decode_general_names(bytes);
        const u32 entry_size = is64 ? 24u : 12u;    // CERT_ALT_NAME_ENTRY
        const u32 header = block.reserve(is64 ? 16u : 8u, 1);
        block.put_u32(header, static_cast<u32>(names.size()));
        const u32 entries =
            names.empty() ? crypt32::GuestBlock::kNull
                          : block.reserve(static_cast<u32>(names.size()) * entry_size, 1);
        if (entries != crypt32::GuestBlock::kNull) block.put_ptr(header + ps, entries);
        // Union member sits after the DWORD choice, pointer-aligned.
        const u32 member = ps;
        for (usize i = 0; i < names.size(); ++i) {
            const auto& name = names[i];
            const u32 entry = entries + static_cast<u32>(i) * entry_size;
            const u32 choice = static_cast<u32>(name.choice) + 1u;
            block.put_u32(entry, choice);
            switch (choice) {
            case 2:    // CERT_ALT_NAME_RFC822_NAME  (IA5String)
            case 3:    // CERT_ALT_NAME_DNS_NAME
            case 7: {  // CERT_ALT_NAME_URL
                std::vector<u16> wide(name.value.begin(), name.value.end());
                block.put_ptr(entry + member, block.add_wstring(wide, 8));
                break;
            }
            case 5:    // CERT_ALT_NAME_DIRECTORY_NAME: encoded Name blob
            case 8:    // CERT_ALT_NAME_IP_ADDRESS: octets
                block.put_u32(entry + member, static_cast<u32>(name.value.size()));
                if (!name.value.empty()) {
                    block.put_ptr(entry + member + ps, block.add_bytes(name.value, 8));
                }
                break;
            case 9: {  // CERT_ALT_NAME_REGISTERED_ID: dotted OID
                block.put_ptr(entry + member,
                              block.add_cstring(x509::oid_to_string(name.value), 8));
                break;
            }
            default: {
                const std::string detail =
                    "CERT_ALT_NAME choice " + std::to_string(choice);
                crypt32::report_unimplemented("CryptDecodeObjectEx", detail.c_str());
                set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
                return 0;
            }
            }
        }
    } else {
        std::vector<std::string> oids;
        if (const u32 error = x509::decode_enhanced_key_usage(bytes, oids); error != 0) {
            set_last_error(error);
            return 0;
        }
        const u32 header = block.reserve(is64 ? 16u : 8u, 1);
        block.put_u32(header, static_cast<u32>(oids.size()));
        if (!oids.empty()) {
            const u32 array = block.reserve(static_cast<u32>(oids.size()) * ps, 8);
            block.put_ptr(header + ps, array);
            for (usize i = 0; i < oids.size(); ++i) {
                block.put_ptr(array + static_cast<u32>(i) * ps,
                              block.add_cstring(oids[i], 8));
            }
        }
    }
    const u32 total = (block.size() + 7u) & ~7u;

    GuestAddr out = 0;
    if ((flags & CRYPT_DECODE_ALLOC_FLAG) != 0) {
        if (struct_info == 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            return 0;
        }
        out = alloc_guest(total);
        if (out == 0) {
            set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        (void)m.write_ptr(struct_info, out);
    } else {
        const u32 capacity = m.read_u32(size_ptr).value_or(0);
        (void)m.write_u32(size_ptr, total);
        if (struct_info == 0) {
            set_last_error(error_codes::ERROR_SUCCESS);
            return 1;
        }
        if (capacity < total) {
            set_last_error(error_codes::ERROR_MORE_DATA);
            return 0;
        }
        out = struct_info;
    }
    auto image = block.resolve(out);
    image.resize(total, 0);
    if (m.memory().write_bytes(out, reinterpret_cast<const Byte*>(image.data()),
                               image.size()).is_err()) {
        crypt32::raise_access_violation(m, out, true);
        return 0;
    }
    (void)m.write_u32(size_ptr, total);
    set_last_error(error_codes::ERROR_SUCCESS);
    return 1;
}

} // namespace vitreo::winapi::crypt32
