// SPDX-License-Identifier: LGPL-2.1-only
/// @file revocation.cpp
/// @brief OCSP and CRL revocation status (see revocation.hpp).
///
/// Sources: RFC 6960 (OCSP: 4.1.1 request, 4.2.1 response, 4.2.2.2
/// authorized responders, 4.2.2.1 time), RFC 5280 (5.1 CertificateList,
/// 5.2.5 issuingDistributionPoint, 4.2.1.13 cRLDistributionPoints, 4.2.2.1
/// authorityInfoAccess), RFC 5019 (GET/POST transport, content types).

#include "winapi/system/crypt32/revocation.hpp"
#include "vitreo/filetime.hpp"

#include "platform/macos/http_client.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <array>
#include <ctime>
#include <map>
#include <mutex>
#include <unordered_map>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr std::string_view kOidOcsp = "1.3.6.1.5.5.7.48.1";
constexpr std::string_view kOidOcspBasic = "1.3.6.1.5.5.7.48.1.1";
constexpr std::string_view kOidOcspSigning = "1.3.6.1.5.5.7.3.9";
constexpr std::string_view kOidAuthorityInfoAccess = "1.3.6.1.5.5.7.1.1";
constexpr std::string_view kOidCrlDistributionPoints = "2.5.29.31";
constexpr std::string_view kOidExtKeyUsage = "2.5.29.37";
constexpr std::string_view kOidDeltaCrlIndicator = "2.5.29.27";
constexpr std::string_view kOidIssuingDistributionPoint = "2.5.29.28";
constexpr std::string_view kOidSha1 = "1.3.14.3.2.26";
/// Clock difference tolerated between this host and the issuer of an answer.
constexpr u64 kSkewFiletime = 5ull * 60ull * 10000000ull;

// ---- DER (definite lengths only: OCSP and CRLs are DER) ---------------------

struct Reader {
    const u8* p{nullptr};
    const u8* end{nullptr};
    [[nodiscard]] bool empty() const { return p >= end; }
};

Reader reader(std::span<const u8> bytes) {
    return {bytes.data(), bytes.data() + bytes.size()};
}

/// Next element: its tag, its contents and the whole encoding.
bool next(Reader& r, u8& tag, std::span<const u8>& content, std::span<const u8>* whole = nullptr) {
    const u8* start = r.p;
    if (r.end - r.p < 2) return false;
    tag = *r.p++;
    usize length = *r.p++;
    if (length & 0x80) {
        const usize count = length & 0x7f;
        if (count == 0 || count > 4 || static_cast<usize>(r.end - r.p) < count) return false;
        length = 0;
        for (usize i = 0; i < count; ++i) length = (length << 8) | *r.p++;
    }
    if (static_cast<usize>(r.end - r.p) < length) return false;
    content = {r.p, length};
    r.p += length;
    if (whole != nullptr) *whole = {start, static_cast<usize>(r.p - start)};
    return true;
}

bool expect(Reader& r, u8 want, std::span<const u8>& content,
            std::span<const u8>* whole = nullptr) {
    Reader saved = r;
    u8 tag = 0;
    if (next(r, tag, content, whole) && tag == want) return true;
    r = saved;
    return false;
}

/// The tag of the next element without consuming it; 0 at the end.
u8 peek(const Reader& r) { return r.empty() ? 0 : *r.p; }

void put_length(std::vector<u8>& out, usize length) {
    if (length < 0x80) {
        out.push_back(static_cast<u8>(length));
    } else if (length < 0x100) {
        out.push_back(0x81);
        out.push_back(static_cast<u8>(length));
    } else {
        out.push_back(0x82);
        out.push_back(static_cast<u8>(length >> 8));
        out.push_back(static_cast<u8>(length));
    }
}

std::vector<u8> element(u8 tag, std::span<const u8> content) {
    std::vector<u8> out{tag};
    put_length(out, content.size());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

void append(std::vector<u8>& to, const std::vector<u8>& from) {
    to.insert(to.end(), from.begin(), from.end());
}

/// UTCTime / GeneralizedTime in the "Z" forms RFC 5280 4.1.2.5 requires.
bool time_to_filetime(u8 tag, std::span<const u8> body, u64& filetime) {
    const auto digits = [&](usize at, usize count, int& value) {
        value = 0;
        if (at + count > body.size()) return false;
        for (usize i = 0; i < count; ++i) {
            const u8 c = body[at + i];
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
        }
        return true;
    };
    std::tm tm{};
    usize at = 0;
    int year = 0;
    if (tag == 0x17) {
        if (!digits(0, 2, year)) return false;
        year += year < 50 ? 2000 : 1900;
        at = 2;
    } else if (tag == 0x18) {
        if (!digits(0, 4, year)) return false;
        at = 4;
    } else {
        return false;
    }
    int month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!digits(at, 2, month) || !digits(at + 2, 2, day) || !digits(at + 4, 2, hour) ||
        !digits(at + 6, 2, minute) || !digits(at + 8, 2, second)) {
        return false;
    }
    at += 10;
    // GeneralizedTime may carry fractional seconds before the Z.
    if (tag == 0x18 && at < body.size() && body[at] == '.') {
        ++at;
        while (at < body.size() && body[at] >= '0' && body[at] <= '9') ++at;
    }
    if (at + 1 != body.size() || body[at] != 'Z') return false;
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    const time_t unix_time = timegm(&tm);
    if (unix_time < 0) return false;
    filetime = filetime_from_unix_seconds(unix_time);
    return true;
}

bool read_time(Reader& r, u64& filetime) {
    u8 tag = 0;
    std::span<const u8> body;
    return next(r, tag, body) && time_to_filetime(tag, body, filetime);
}

/// The hash a signature algorithm identifier names, for
/// verify_message_signature. Empty for algorithms that function cannot check
/// (RSASSA-PSS, EdDSA).
std::string_view signature_hash(std::string_view oid) {
    if (oid == "1.2.840.113549.1.1.5" || oid == "1.2.840.10045.4.1") return "SHA1";
    if (oid == "1.2.840.113549.1.1.11" || oid == "1.2.840.10045.4.3.2") return "SHA256";
    if (oid == "1.2.840.113549.1.1.12" || oid == "1.2.840.10045.4.3.3") return "SHA384";
    if (oid == "1.2.840.113549.1.1.13" || oid == "1.2.840.10045.4.3.4") return "SHA512";
    return {};
}

/// AlgorithmIdentifier ::= SEQUENCE { algorithm OID, parameters ANY OPTIONAL }
bool read_algorithm(Reader& r, std::string& oid) {
    std::span<const u8> sequence, id;
    if (!expect(r, 0x30, sequence)) return false;
    Reader inner = reader(sequence);
    if (!expect(inner, 0x06, id)) return false;
    oid = x509::oid_to_string(id);
    return true;
}

/// BIT STRING with no unused bits.
bool read_bit_string(Reader& r, std::span<const u8>& bits) {
    std::span<const u8> content;
    if (!expect(r, 0x03, content) || content.empty() || content[0] != 0) return false;
    bits = content.subspan(1);
    return true;
}

bool signed_by(const x509::PublicKeyInfo& key, std::string_view algorithm_oid,
               std::span<const u8> message, std::span<const u8> signature) {
    const std::string_view hash = signature_hash(algorithm_oid);
    if (hash.empty()) {
        report_unimplemented("CertGetCertificateChain",
                             "revocation answers signed with RSASSA-PSS or EdDSA");
        return false;
    }
    return verify_message_signature(key, hash, message, signature);
}

std::array<u8, CC_SHA1_DIGEST_LENGTH> sha1(std::span<const u8> bytes) {
    std::array<u8, CC_SHA1_DIGEST_LENGTH> digest{};
    CC_SHA1(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest.data());
    return digest;
}

bool is_http_url(std::string_view url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

const x509::Extension* find_extension(const x509::ParsedCertificate& cert,
                                      std::string_view oid) {
    for (const auto& extension : cert.extensions) {
        if (extension.oid == oid) return &extension;
    }
    return nullptr;
}

/// INTEGER contents without the sign-padding zero octets, for comparing
/// serial numbers that two encoders may have padded differently.
std::span<const u8> trimmed(std::span<const u8> integer) {
    while (integer.size() > 1 && integer.front() == 0) integer = integer.subspan(1);
    return integer;
}

bool same_bytes(std::span<const u8> a, std::span<const u8> b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

/// An answer's window holds at @p now: issued no later than now and, when it
/// names an expiry, not yet expired (RFC 6960 4.2.2.1, RFC 5280 6.3.3).
bool current(u64 this_update, u64 next_update, u64 now) {
    if (this_update > now + kSkewFiletime) return false;
    return next_update == 0 || next_update + kSkewFiletime >= now;
}

}  // namespace

// ---- Addresses ---------------------------------------------------------------

std::vector<std::string> ocsp_urls(const x509::ParsedCertificate& cert) {
    std::vector<std::string> urls;
    const x509::Extension* extension = find_extension(cert, kOidAuthorityInfoAccess);
    if (extension == nullptr) return urls;
    Reader r = reader(extension->value);
    std::span<const u8> sequence;
    if (!expect(r, 0x30, sequence)) return urls;
    Reader list = reader(sequence);
    std::span<const u8> access;
    while (expect(list, 0x30, access)) {
        Reader a = reader(access);
        std::span<const u8> method, location;
        if (!expect(a, 0x06, method) || x509::oid_to_string(method) != kOidOcsp) continue;
        // GeneralName uniformResourceIdentifier [6] IA5String
        if (!expect(a, 0x86, location)) continue;
        std::string url(location.begin(), location.end());
        if (is_http_url(url)) urls.push_back(std::move(url));
    }
    return urls;
}

std::vector<std::string> crl_urls(const x509::ParsedCertificate& cert) {
    std::vector<std::string> urls;
    const x509::Extension* extension = find_extension(cert, kOidCrlDistributionPoints);
    if (extension == nullptr) return urls;
    Reader r = reader(extension->value);
    std::span<const u8> sequence;
    if (!expect(r, 0x30, sequence)) return urls;
    Reader points = reader(sequence);
    std::span<const u8> point;
    while (expect(points, 0x30, point)) {
        // DistributionPoint ::= SEQUENCE { distributionPoint [0], reasons [1],
        // cRLIssuer [2] }. A point limited to some reasons, or issued by
        // another authority, is not a full answer for this certificate.
        Reader p = reader(point);
        std::span<const u8> name, other;
        if (!expect(p, 0xA0, name)) continue;
        if (expect(p, 0x81, other) || expect(p, 0xA1, other) || expect(p, 0xA2, other)) continue;
        Reader n = reader(name);
        std::span<const u8> full_name;
        if (!expect(n, 0xA0, full_name)) continue;   // fullName [0] GeneralNames
        Reader names = reader(full_name);
        u8 tag = 0;
        std::span<const u8> value;
        while (next(names, tag, value)) {
            if (tag != 0x86) continue;
            std::string url(value.begin(), value.end());
            if (is_http_url(url)) urls.push_back(std::move(url));
        }
    }
    return urls;
}

// ---- OCSP --------------------------------------------------------------------

std::vector<u8> build_ocsp_request(const x509::ParsedCertificate& subject,
                                   const x509::ParsedCertificate& issuer) {
    // CertID ::= SEQUENCE { hashAlgorithm, issuerNameHash, issuerKeyHash,
    //                       serialNumber }
    const auto name_hash = sha1(subject.issuer_der);
    const auto key_hash = sha1(issuer.spki.key);
    std::vector<u8> algorithm = element(0x06, x509::encode_oid(kOidSha1));
    append(algorithm, {0x05, 0x00});
    std::vector<u8> cert_id = element(0x30, algorithm);
    append(cert_id, element(0x04, name_hash));
    append(cert_id, element(0x04, key_hash));
    append(cert_id, element(0x02, subject.serial));
    // Request ::= SEQUENCE { reqCert CertID }; requestList SEQUENCE OF Request;
    // TBSRequest ::= SEQUENCE { requestList }; OCSPRequest ::= SEQUENCE { tbs }
    const std::vector<u8> request = element(0x30, element(0x30, cert_id));
    const std::vector<u8> tbs = element(0x30, element(0x30, request));
    return element(0x30, tbs);
}

std::optional<RevocationAnswer> evaluate_ocsp_response(
    std::span<const u8> der, const x509::ParsedCertificate& subject,
    const x509::ParsedCertificate& issuer, u64 now_filetime) {
    // OCSPResponse ::= SEQUENCE { responseStatus ENUMERATED,
    //                             responseBytes [0] EXPLICIT ResponseBytes }
    Reader top = reader(der);
    std::span<const u8> response, status, bytes_tagged, response_bytes, type, octets;
    if (!expect(top, 0x30, response)) return std::nullopt;
    Reader r = reader(response);
    if (!expect(r, 0x0A, status) || status.size() != 1 || status[0] != 0) return std::nullopt;
    if (!expect(r, 0xA0, bytes_tagged)) return std::nullopt;
    Reader tagged = reader(bytes_tagged);
    if (!expect(tagged, 0x30, response_bytes)) return std::nullopt;
    Reader rb = reader(response_bytes);
    if (!expect(rb, 0x06, type) || x509::oid_to_string(type) != kOidOcspBasic) return std::nullopt;
    if (!expect(rb, 0x04, octets)) return std::nullopt;

    // BasicOCSPResponse ::= SEQUENCE { tbsResponseData, signatureAlgorithm,
    //                                  signature BIT STRING, certs [0] }
    Reader basic_outer = reader(octets);
    std::span<const u8> basic, tbs, tbs_whole, signature, certs_tagged;
    if (!expect(basic_outer, 0x30, basic)) return std::nullopt;
    Reader b = reader(basic);
    if (!expect(b, 0x30, tbs, &tbs_whole)) return std::nullopt;
    std::string algorithm;
    if (!read_algorithm(b, algorithm) || !read_bit_string(b, signature)) return std::nullopt;

    // Who signed it: the issuer itself, or a responder certificate the issuer
    // signed that carries id-kp-OCSPSigning and is valid now (RFC 6960
    // 4.2.2.2).
    bool authentic = signed_by(issuer.spki, algorithm, tbs_whole, signature);
    StrongSignature signer;
    if (authentic) signer = strong_signature(algorithm, issuer.spki);
    if (!authentic && expect(b, 0xA0, certs_tagged)) {
        Reader ct = reader(certs_tagged);
        std::span<const u8> list;
        if (expect(ct, 0x30, list)) {
            Reader certificates = reader(list);
            std::span<const u8> body, whole;
            while (!authentic && expect(certificates, 0x30, body, &whole)) {
                const auto responder = x509::parse_certificate(whole);
                if (!responder) continue;
                if (now_filetime < responder->not_before_filetime ||
                    now_filetime > responder->not_after_filetime) {
                    continue;
                }
                const x509::Extension* usage = find_extension(*responder, kOidExtKeyUsage);
                std::vector<std::string> usages;
                if (usage == nullptr ||
                    x509::decode_enhanced_key_usage(usage->value, usages) != 0 ||
                    std::find(usages.begin(), usages.end(), kOidOcspSigning) == usages.end()) {
                    continue;
                }
                if (!certificate_signed_by(*responder, issuer)) continue;
                authentic = signed_by(responder->spki, algorithm, tbs_whole, signature);
                if (authentic) signer = strong_signature(algorithm, responder->spki);
            }
        }
    }
    if (!authentic) return std::nullopt;

    // ResponseData ::= SEQUENCE { version [0] DEFAULT v1, responderID,
    //                             producedAt, responses, extensions [1] }
    Reader data = reader(tbs);
    std::span<const u8> skipped, responses;
    (void)expect(data, 0xA0, skipped);
    u8 tag = 0;
    if (!next(data, tag, skipped) || (tag != 0xA1 && tag != 0xA2)) return std::nullopt;
    u64 produced_at = 0;
    if (!read_time(data, produced_at)) return std::nullopt;
    if (!expect(data, 0x30, responses)) return std::nullopt;

    const auto name_hash = sha1(subject.issuer_der);
    const auto key_hash = sha1(issuer.spki.key);
    Reader list = reader(responses);
    std::span<const u8> single;
    while (expect(list, 0x30, single)) {
        // SingleResponse ::= SEQUENCE { certID, certStatus, thisUpdate,
        //                               nextUpdate [0] EXPLICIT, ext [1] }
        Reader s = reader(single);
        std::span<const u8> cert_id, hash_name, hash_key, serial;
        if (!expect(s, 0x30, cert_id)) continue;
        Reader id = reader(cert_id);
        std::string hash_oid;
        if (!read_algorithm(id, hash_oid) || !expect(id, 0x04, hash_name) ||
            !expect(id, 0x04, hash_key) || !expect(id, 0x02, serial)) {
            continue;
        }
        // The request named SHA-1; a responder answers with the CertID asked.
        if (hash_oid != kOidSha1 || !same_bytes(hash_name, name_hash) ||
            !same_bytes(hash_key, key_hash) ||
            !same_bytes(trimmed(serial), trimmed(subject.serial))) {
            continue;
        }
        std::span<const u8> state;
        if (!next(s, tag, state)) return std::nullopt;
        RevocationAnswer answer;
        answer.source = RevocationSource::Ocsp;
        answer.signature = signer;
        if (tag == 0x80) {
            answer.status = RevocationStatus::Good;       // good [0] IMPLICIT NULL
        } else if (tag == 0xA1) {
            answer.status = RevocationStatus::Revoked;    // revoked [1] RevokedInfo
        } else {
            return std::nullopt;                          // unknown [2]
        }
        if (!read_time(s, answer.this_update_filetime)) return std::nullopt;
        std::span<const u8> next_tagged;
        if (expect(s, 0xA0, next_tagged)) {
            Reader n = reader(next_tagged);
            if (!read_time(n, answer.next_update_filetime)) return std::nullopt;
        }
        if (!current(answer.this_update_filetime, answer.next_update_filetime, now_filetime)) {
            return std::nullopt;
        }
        return answer;
    }
    return std::nullopt;
}

// ---- CRL ---------------------------------------------------------------------

std::optional<RevocationAnswer> evaluate_crl(
    std::span<const u8> der, const x509::ParsedCertificate& subject,
    const x509::ParsedCertificate& issuer, u64 now_filetime) {
    // CertificateList ::= SEQUENCE { tbsCertList, signatureAlgorithm,
    //                                signatureValue BIT STRING }
    Reader top = reader(der);
    std::span<const u8> list, tbs, tbs_whole, signature;
    if (!expect(top, 0x30, list)) return std::nullopt;
    Reader l = reader(list);
    if (!expect(l, 0x30, tbs, &tbs_whole)) return std::nullopt;
    std::string algorithm;
    if (!read_algorithm(l, algorithm) || !read_bit_string(l, signature)) return std::nullopt;

    // TBSCertList ::= SEQUENCE { version OPTIONAL, signature, issuer,
    //   thisUpdate, nextUpdate OPTIONAL, revokedCertificates OPTIONAL,
    //   crlExtensions [0] EXPLICIT OPTIONAL }
    Reader t = reader(tbs);
    std::span<const u8> skipped, issuer_name, issuer_whole;
    (void)expect(t, 0x02, skipped);
    std::string inner_algorithm;
    if (!read_algorithm(t, inner_algorithm) || inner_algorithm != algorithm) return std::nullopt;
    if (!expect(t, 0x30, issuer_name, &issuer_whole)) return std::nullopt;
    // The CRL must come from the authority that issued the certificate; an
    // indirect CRL (another issuer) is not accepted.
    if (!same_bytes(issuer_whole, subject.issuer_der)) return std::nullopt;
    RevocationAnswer answer;
    if (!read_time(t, answer.this_update_filetime)) return std::nullopt;
    if (peek(t) == 0x17 || peek(t) == 0x18) {
        if (!read_time(t, answer.next_update_filetime)) return std::nullopt;
    }
    std::span<const u8> revoked;
    const bool has_revoked = expect(t, 0x30, revoked);

    // Extensions that change what the list covers (RFC 5280 5.2).
    std::span<const u8> extensions_tagged;
    if (expect(t, 0xA0, extensions_tagged)) {
        Reader et = reader(extensions_tagged);
        std::span<const u8> extensions;
        if (!expect(et, 0x30, extensions)) return std::nullopt;
        Reader es = reader(extensions);
        std::span<const u8> extension;
        while (expect(es, 0x30, extension)) {
            Reader e = reader(extension);
            std::span<const u8> id, flag, value;
            if (!expect(e, 0x06, id)) return std::nullopt;
            const std::string oid = x509::oid_to_string(id);
            const bool critical = expect(e, 0x01, flag) && !flag.empty() && flag[0] != 0;
            if (!expect(e, 0x04, value)) return std::nullopt;
            if (oid == kOidDeltaCrlIndicator) return std::nullopt;   // a delta, not a full list
            if (oid == kOidIssuingDistributionPoint) {
                // IssuingDistributionPoint ::= SEQUENCE { distributionPoint [0],
                //   onlyContainsUserCerts [1], onlyContainsCACerts [2],
                //   onlySomeReasons [3], indirectCRL [4],
                //   onlyContainsAttributeCerts [5] }
                Reader v = reader(value);
                std::span<const u8> idp;
                if (!expect(v, 0x30, idp)) return std::nullopt;
                Reader fields = reader(idp);
                const bool subject_is_ca = x509::basic_constraints(subject).ca;
                u8 tag = 0;
                std::span<const u8> field;
                while (next(fields, tag, field)) {
                    const bool set = !field.empty() && field[0] != 0;
                    if (tag == 0x81 && set && subject_is_ca) return std::nullopt;
                    if (tag == 0x82 && set && !subject_is_ca) return std::nullopt;
                    if (tag == 0x83) return std::nullopt;
                    if ((tag == 0x84 || tag == 0x85) && set) return std::nullopt;
                }
                continue;
            }
            // RFC 5280 5.2: a list with a critical extension that is not
            // understood must not be used.
            if (critical && oid != "2.5.29.35" && oid != "2.5.29.20") return std::nullopt;
        }
    }

    if (!signed_by(issuer.spki, algorithm, tbs_whole, signature)) return std::nullopt;
    answer.signature = strong_signature(algorithm, issuer.spki);
    if (!current(answer.this_update_filetime, answer.next_update_filetime, now_filetime)) {
        return std::nullopt;
    }
    if (has_revoked) {
        Reader entries = reader(revoked);
        std::span<const u8> entry;
        while (expect(entries, 0x30, entry)) {
            Reader e = reader(entry);
            std::span<const u8> serial;
            if (!expect(e, 0x02, serial)) return std::nullopt;
            if (same_bytes(trimmed(serial), trimmed(subject.serial))) {
                answer.status = RevocationStatus::Revoked;
                return answer;
            }
        }
    }
    answer.status = RevocationStatus::Good;
    return answer;
}

// ---- Retrieval and cache -----------------------------------------------------

namespace {

std::mutex g_cache_mutex;
std::map<std::vector<u8>, RevocationAnswer> g_cache;

std::vector<u8> cache_key(const x509::ParsedCertificate& subject,
                          const x509::ParsedCertificate& issuer) {
    std::vector<u8> key(issuer.spki_der.begin(), issuer.spki_der.end());
    key.insert(key.end(), subject.serial.begin(), subject.serial.end());
    return key;
}

std::optional<std::vector<u8>> host_fetch(const std::string& url,
                                          const std::string& content_type,
                                          const std::vector<u8>& body) {
    std::unordered_map<std::string, std::string> headers;
    if (!content_type.empty()) headers["Content-Type"] = content_type;
    const auto response = platform::macos::http_request(body.empty() ? "GET" : "POST", url, headers, body);
    if (!response.success || response.status_code != 200) return std::nullopt;
    return response.body;
}

}  // namespace

void clear_revocation_cache() {
    std::lock_guard lock(g_cache_mutex);
    g_cache.clear();
}

std::optional<RevocationAnswer> check_revocation(
    const x509::ParsedCertificate& subject, const x509::ParsedCertificate& issuer,
    u64 now_filetime, bool cache_only, const RevocationFetch& fetch,
    const StrongSignPolicy* strong_sign, bool* weak_answer) {
    if (weak_answer != nullptr) *weak_answer = false;
    const auto accepts = [&](const RevocationAnswer& answer) {
        const bool check = strong_sign != nullptr &&
            (answer.source == RevocationSource::Crl ? strong_sign->check_crl : strong_sign->check_ocsp);
        if (!check || strong_sign->accepts_signature(answer.signature)) return true;
        if (weak_answer != nullptr) *weak_answer = true;
        return false;
    };
    const std::vector<u8> key = cache_key(subject, issuer);
    {
        std::lock_guard lock(g_cache_mutex);
        const auto cached = g_cache.find(key);
        if (cached != g_cache.end()) {
            // A revocation is final; a good answer is used until it expires.
            if (cached->second.status == RevocationStatus::Revoked ||
                current(cached->second.this_update_filetime,
                        cached->second.next_update_filetime, now_filetime)) {
                if (accepts(cached->second)) return cached->second;
            } else {
                g_cache.erase(cached);
            }
        }
    }
    if (cache_only) return std::nullopt;

    const RevocationFetch& get = fetch ? fetch : RevocationFetch(host_fetch);
    std::optional<RevocationAnswer> answer;
    const std::vector<u8> request = build_ocsp_request(subject, issuer);
    for (const std::string& url : ocsp_urls(subject)) {
        const auto body = get(url, "application/ocsp-request", request);
        if (body) answer = evaluate_ocsp_response(*body, subject, issuer, now_filetime);
        if (answer && accepts(*answer)) break;
        answer.reset();
    }
    if (!answer) {
        for (const std::string& url : crl_urls(subject)) {
            const auto body = get(url, "", {});
            if (body) answer = evaluate_crl(*body, subject, issuer, now_filetime);
            if (answer && accepts(*answer)) break;
            answer.reset();
        }
    }
    if (answer) {
        if (weak_answer != nullptr) *weak_answer = false;
        std::lock_guard lock(g_cache_mutex);
        g_cache[key] = *answer;
    }
    return answer;
}

}  // namespace vitreo::winapi::crypt32
