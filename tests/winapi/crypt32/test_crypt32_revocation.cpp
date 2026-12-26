// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_crypt32_revocation.cpp
/// @brief OCSP (RFC 6960) and CRL (RFC 5280) revocation answers.
///
/// The fixtures come from an independent implementation, OpenSSL 3.6.0:
///   openssl req -x509 ... -subj "/CN=Vitreo Revocation Test CA"      (ca)
///   openssl ca ... -extensions leaf                                   (good, revoked: CDP + OCSP)
///   openssl ca ... -extensions leafcrlonly                            (crlonly: CDP only)
///   openssl ca -gencrl                                                (empty.crl, before the revocation)
///   openssl ca -revoke revoked.pem ; openssl ca -gencrl               (ca.crl)
///   openssl ocsp -issuer ca.pem -cert X.pem -no_nonce -reqout X.req
///   openssl ocsp -index index.txt -CA ca.pem -rsigner S -rkey S.key -reqin X.req -respout ...
/// with S the authority itself (direct), a certificate it issued with
/// extendedKeyUsage=OCSPSigning (delegated), one it issued without that usage
/// (badsigner), and an unrelated authority (othersigner). The expected
/// statuses are the ones OpenSSL was told to issue.

#include <gtest/gtest.h>

#include "winapi/system/crypt32/revocation.hpp"

#include <string>
#include <vector>

#include "fixtures/revocation/revocation_fixtures.inc"

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::crypt32;

namespace {

constexpr u64 filetime_of(u64 unix_seconds) {
    return (unix_seconds + 11644473600ULL) * 10000000ULL;
}
constexpr u64 kBeforeIssue = filetime_of(1767225600);   // 2026-01-01
constexpr u64 kWithin = filetime_of(1798761600);        // 2027-01-01
constexpr u64 kAfterExpiry = filetime_of(2114380800);   // 2037-01-01
constexpr u64 kIssued = filetime_of(1794447191);        // 2026-11-12 01:33:11Z

x509::ParsedCertificate parsed(const std::vector<u8>& der) {
    auto cert = x509::parse_certificate(der);
    EXPECT_TRUE(cert.has_value());
    return cert.value_or(x509::ParsedCertificate{});
}

struct Pki {
    x509::ParsedCertificate ca = parsed(kCa);
    x509::ParsedCertificate good = parsed(kGood);
    x509::ParsedCertificate revoked = parsed(kRevoked);
    x509::ParsedCertificate crl_only = parsed(kCrlOnly);
};

}  // namespace

TEST(Crypt32Revocation, AddressesComeFromTheCertificate) {
    const Pki pki;
    EXPECT_EQ(ocsp_urls(pki.good), std::vector<std::string>{"http://revocation.test/ocsp"});
    EXPECT_EQ(crl_urls(pki.good), std::vector<std::string>{"http://revocation.test/ca.crl"});
    EXPECT_TRUE(ocsp_urls(pki.crl_only).empty());
    EXPECT_EQ(crl_urls(pki.crl_only), std::vector<std::string>{"http://revocation.test/ca.crl"});
    EXPECT_TRUE(ocsp_urls(pki.ca).empty());
    EXPECT_TRUE(crl_urls(pki.ca).empty());
}

TEST(Crypt32Revocation, RequestIsTheOneOpenSslBuilds) {
    const Pki pki;
    EXPECT_EQ(build_ocsp_request(pki.good, pki.ca), kGoodRequest);
    EXPECT_EQ(build_ocsp_request(pki.revoked, pki.ca), kRevokedRequest);
}

TEST(Crypt32Revocation, OcspSignedByTheIssuer) {
    const Pki pki;
    const auto good = evaluate_ocsp_response(kGoodDirect, pki.good, pki.ca, kWithin);
    ASSERT_TRUE(good.has_value());
    EXPECT_EQ(good->status, RevocationStatus::Good);
    EXPECT_EQ(good->this_update_filetime, kIssued);
    EXPECT_NE(good->next_update_filetime, 0u);
    const auto revoked = evaluate_ocsp_response(kRevokedDirect, pki.revoked, pki.ca, kWithin);
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked->status, RevocationStatus::Revoked);
}

TEST(Crypt32Revocation, OcspSignedByADelegatedResponder) {
    const Pki pki;
    const auto good = evaluate_ocsp_response(kGoodDelegated, pki.good, pki.ca, kWithin);
    ASSERT_TRUE(good.has_value());
    EXPECT_EQ(good->status, RevocationStatus::Good);
    const auto revoked = evaluate_ocsp_response(kRevokedDelegated, pki.revoked, pki.ca, kWithin);
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked->status, RevocationStatus::Revoked);
}

TEST(Crypt32Revocation, OcspFromAnUnauthorizedSignerIsNoAnswer) {
    const Pki pki;
    // Issued by the authority, but without id-kp-OCSPSigning.
    EXPECT_FALSE(evaluate_ocsp_response(kGoodBadSigner, pki.good, pki.ca, kWithin));
    // Signed by an unrelated authority.
    EXPECT_FALSE(evaluate_ocsp_response(kGoodOtherSigner, pki.good, pki.ca, kWithin));
}

TEST(Crypt32Revocation, OcspAboutAnotherCertificateIsNoAnswer) {
    const Pki pki;
    EXPECT_FALSE(evaluate_ocsp_response(kGoodDirect, pki.revoked, pki.ca, kWithin));
    EXPECT_FALSE(evaluate_ocsp_response(kRevokedDirect, pki.good, pki.ca, kWithin));
}

TEST(Crypt32Revocation, OcspOutsideItsWindowIsNoAnswer) {
    const Pki pki;
    EXPECT_FALSE(evaluate_ocsp_response(kGoodDirect, pki.good, pki.ca, kBeforeIssue));
    EXPECT_FALSE(evaluate_ocsp_response(kGoodDirect, pki.good, pki.ca, kAfterExpiry));
}

TEST(Crypt32Revocation, OcspThatIsDamagedIsNoAnswer) {
    const Pki pki;
    // Every byte of the signed response data and of the signature matters.
    // (The certificate OpenSSL appends after them is not used when the
    // authority signed the response itself.)
    for (const usize at : {usize{40}, usize{90}, usize{150}, usize{300}}) {
        std::vector<u8> tampered = kGoodDirect;
        tampered[at] ^= 0x01;
        EXPECT_FALSE(evaluate_ocsp_response(tampered, pki.good, pki.ca, kWithin)) << at;
    }
    const std::vector<u8> truncated(kGoodDirect.begin(), kGoodDirect.begin() + 100);
    EXPECT_FALSE(evaluate_ocsp_response(truncated, pki.good, pki.ca, kWithin));
    EXPECT_FALSE(evaluate_ocsp_response({}, pki.good, pki.ca, kWithin));
    // OCSPResponse { responseStatus tryLater(3) }: no responseBytes.
    const std::vector<u8> try_later = {0x30, 0x03, 0x0A, 0x01, 0x03};
    EXPECT_FALSE(evaluate_ocsp_response(try_later, pki.good, pki.ca, kWithin));
}

TEST(Crypt32Revocation, CrlListsTheRevokedSerialOnly) {
    const Pki pki;
    const auto revoked = evaluate_crl(kCrl, pki.revoked, pki.ca, kWithin);
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked->status, RevocationStatus::Revoked);
    const auto good = evaluate_crl(kCrl, pki.good, pki.ca, kWithin);
    ASSERT_TRUE(good.has_value());
    EXPECT_EQ(good->status, RevocationStatus::Good);
    EXPECT_EQ(good->this_update_filetime, kIssued);
    // The list issued before the revocation has no entries at all.
    const auto earlier = evaluate_crl(kEmptyCrl, pki.revoked, pki.ca, kWithin);
    ASSERT_TRUE(earlier.has_value());
    EXPECT_EQ(earlier->status, RevocationStatus::Good);
}

TEST(Crypt32Revocation, CrlFromAnotherAuthorityOrDamagedIsNoAnswer) {
    const Pki pki;
    EXPECT_FALSE(evaluate_crl(kOtherCrl, pki.good, pki.ca, kWithin));
    std::vector<u8> tampered = kCrl;
    tampered[tampered.size() - 5] ^= 0x01;   // inside the signature
    EXPECT_FALSE(evaluate_crl(tampered, pki.revoked, pki.ca, kWithin));
    EXPECT_FALSE(evaluate_crl({}, pki.good, pki.ca, kWithin));
    EXPECT_FALSE(evaluate_crl(kGoodDirect, pki.good, pki.ca, kWithin));
}

TEST(Crypt32Revocation, CrlOutsideItsWindowIsNoAnswer) {
    const Pki pki;
    EXPECT_FALSE(evaluate_crl(kCrl, pki.good, pki.ca, kBeforeIssue));
    EXPECT_FALSE(evaluate_crl(kCrl, pki.good, pki.ca, kAfterExpiry));
}

TEST(Crypt32Revocation, OcspIsAskedFirstThenTheCrl) {
    const Pki pki;
    clear_revocation_cache();
    std::vector<std::string> asked;
    const RevocationFetch ocsp_answers = [&](const std::string& url, const std::string& type,
                                             const std::vector<u8>& body)
        -> std::optional<std::vector<u8>> {
        asked.push_back(url);
        if (url == "http://revocation.test/ocsp") {
            EXPECT_EQ(type, "application/ocsp-request");
            EXPECT_EQ(body, kRevokedRequest);
            return kRevokedDirect;
        }
        return std::nullopt;
    };
    const auto first = check_revocation(pki.revoked, pki.ca, kWithin, false, ocsp_answers);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->status, RevocationStatus::Revoked);
    EXPECT_EQ(asked, std::vector<std::string>{"http://revocation.test/ocsp"});

    // The responder is down: the CRL answers.
    clear_revocation_cache();
    asked.clear();
    const RevocationFetch crl_answers = [&](const std::string& url, const std::string&,
                                            const std::vector<u8>& body)
        -> std::optional<std::vector<u8>> {
        asked.push_back(url);
        if (url == "http://revocation.test/ca.crl") {
            EXPECT_TRUE(body.empty());
            return kCrl;
        }
        return std::nullopt;
    };
    const auto second = check_revocation(pki.good, pki.ca, kWithin, false, crl_answers);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->status, RevocationStatus::Good);
    EXPECT_EQ(asked, (std::vector<std::string>{"http://revocation.test/ocsp",
                                               "http://revocation.test/ca.crl"}));
    clear_revocation_cache();
}

TEST(Crypt32Revocation, AnswersAreCachedUntilTheyExpire) {
    const Pki pki;
    clear_revocation_cache();
    int fetches = 0;
    const RevocationFetch fetch = [&](const std::string& url, const std::string&,
                                      const std::vector<u8>&) -> std::optional<std::vector<u8>> {
        ++fetches;
        if (url == "http://revocation.test/ocsp") return kGoodDirect;
        return std::nullopt;
    };
    // Nothing cached: a cache-only check has no answer and asks nobody.
    EXPECT_FALSE(check_revocation(pki.good, pki.ca, kWithin, true, fetch));
    EXPECT_EQ(fetches, 0);
    ASSERT_TRUE(check_revocation(pki.good, pki.ca, kWithin, false, fetch));
    EXPECT_EQ(fetches, 1);
    // Cached: no retrieval, cache-only or not.
    EXPECT_TRUE(check_revocation(pki.good, pki.ca, kWithin, true, fetch));
    EXPECT_TRUE(check_revocation(pki.good, pki.ca, kWithin, false, fetch));
    EXPECT_EQ(fetches, 1);
    // Expired: the cached answer is dropped. The responder returns the same
    // expired response, so the CRL address is asked as well; neither answers.
    EXPECT_FALSE(check_revocation(pki.good, pki.ca, kAfterExpiry, false, fetch));
    EXPECT_EQ(fetches, 3);
    clear_revocation_cache();
}

TEST(Crypt32Revocation, NoAnswerWhenNothingCanBeFetched) {
    const Pki pki;
    clear_revocation_cache();
    const RevocationFetch nothing = [](const std::string&, const std::string&,
                                       const std::vector<u8>&) -> std::optional<std::vector<u8>> {
        return std::nullopt;
    };
    EXPECT_FALSE(check_revocation(pki.good, pki.ca, kWithin, false, nothing));
    // A response that is not an answer does not get cached either.
    const RevocationFetch garbage = [](const std::string&, const std::string&,
                                       const std::vector<u8>&) -> std::optional<std::vector<u8>> {
        return std::vector<u8>{0x30, 0x03, 0x0A, 0x01, 0x03};
    };
    EXPECT_FALSE(check_revocation(pki.good, pki.ca, kWithin, false, garbage));
    EXPECT_FALSE(check_revocation(pki.good, pki.ca, kWithin, true, garbage));
}
