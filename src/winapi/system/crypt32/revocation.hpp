// SPDX-License-Identifier: LGPL-2.1-only
/// @file revocation.hpp
/// @brief Certificate revocation status: OCSP (RFC 6960) and CRLs (RFC 5280
///        section 5), fetched from the addresses the certificate names.
///
/// Windows asks the certificate's OCSP responder first and falls back to its
/// CRL distribution points; CertGetCertificateChain reports the answer on the
/// chain element. An answer counts only when it is about this certificate,
/// is inside its validity window, and is signed by the certificate's issuer
/// (or, for OCSP, by a responder the issuer delegated to with
/// id-kp-OCSPSigning). Anything else is "no answer", which the chain engine
/// reports as revocation offline.
#pragma once

#include "x509_parse.hpp"
#include "strong_sign_policy.hpp"

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::inline crypt32 {

enum class RevocationStatus : u8 { Good, Revoked };
enum class RevocationSource : u8 { Crl, Ocsp };

struct RevocationAnswer {
    RevocationStatus status{RevocationStatus::Good};
    u64 this_update_filetime{0};   ///< when the answer was issued
    u64 next_update_filetime{0};   ///< 0 when the answer names no expiry
    RevocationSource source{RevocationSource::Crl};
    StrongSignature signature;
};

/// OCSP responder addresses (authorityInfoAccess id-ad-ocsp) and CRL
/// addresses (cRLDistributionPoints fullName URIs), http(s) only, in order.
[[nodiscard]] std::vector<std::string> ocsp_urls(const x509::ParsedCertificate& cert);
[[nodiscard]] std::vector<std::string> crl_urls(const x509::ParsedCertificate& cert);

/// DER OCSPRequest for @p subject: one CertID with SHA-1 hashes of the
/// issuer's name and key, no nonce, unsigned.
[[nodiscard]] std::vector<u8> build_ocsp_request(const x509::ParsedCertificate& subject,
                                                 const x509::ParsedCertificate& issuer);

/// The status an OCSPResponse gives @p subject, or nullopt when the response
/// is not a usable answer at @p now_filetime.
[[nodiscard]] std::optional<RevocationAnswer> evaluate_ocsp_response(
    std::span<const u8> der, const x509::ParsedCertificate& subject,
    const x509::ParsedCertificate& issuer, u64 now_filetime);

/// The status a CertificateList gives @p subject, or nullopt when the CRL is
/// not a usable answer at @p now_filetime.
[[nodiscard]] std::optional<RevocationAnswer> evaluate_crl(
    std::span<const u8> der, const x509::ParsedCertificate& subject,
    const x509::ParsedCertificate& issuer, u64 now_filetime);

/// One retrieval: POST when @p body is non-empty, GET otherwise. Returns the
/// response body of a 200, nullopt otherwise.
using RevocationFetch = std::function<std::optional<std::vector<u8>>(
    const std::string& url, const std::string& content_type, const std::vector<u8>& body)>;

/// The status of @p subject, issued by @p issuer: from this process's cache
/// while the cached answer is current, otherwise (unless @p cache_only) from
/// the OCSP responders and then the CRL addresses the certificate names.
/// nullopt when no usable answer was obtained. @p fetch defaults to the host
/// HTTP client. @p weak_answer receives true if a policy rejected a usable
/// response for strength (including a cached one) and no accepted answer won.
[[nodiscard]] std::optional<RevocationAnswer> check_revocation(
    const x509::ParsedCertificate& subject, const x509::ParsedCertificate& issuer,
    u64 now_filetime, bool cache_only, const RevocationFetch& fetch = {},
    const StrongSignPolicy* strong_sign = nullptr, bool* weak_answer = nullptr);

/// Forget every cached answer (tests).
void clear_revocation_cache();

}  // namespace vitreo::winapi::crypt32
