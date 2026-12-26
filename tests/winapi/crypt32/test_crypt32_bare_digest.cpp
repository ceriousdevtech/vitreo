/// @file test_crypt32_bare_digest.cpp
/// @brief verify_message_signature's legacy countersignature form.
///
/// Symantec/Thawte timestamp countersignatures (e.g. the one on
/// uplay_r1_loader64.dll, which Windows reports Valid) put the bare SHA-1 in
/// the PKCS#1 v1.5 block with no DigestInfo. Authenticode accepts that for
/// the countersigner (CRYPT_NOHASHOID); every other check stays strict.

#include <gtest/gtest.h>

#include "winapi/system/crypt32/crypt32_internal.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>

#include <string_view>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

std::vector<u8> bytes_of(CFDataRef data) {
    const auto* p = CFDataGetBytePtr(data);
    return {p, p + CFDataGetLength(data)};
}

struct RsaPair {
    SecKeyRef priv{nullptr};
    x509::PublicKeyInfo pub;
    RsaPair() {
        const int bits = 2048;
        CFNumberRef size = CFNumberCreate(nullptr, kCFNumberIntType, &bits);
        const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
        const void* values[] = {kSecAttrKeyTypeRSA, size};
        CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, values, 2,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        priv = SecKeyCreateRandomKey(attrs, nullptr);
        CFRelease(attrs);
        CFRelease(size);
        SecKeyRef public_key = SecKeyCopyPublicKey(priv);
        CFDataRef external = SecKeyCopyExternalRepresentation(public_key, nullptr);
        pub.algorithm.oid = "1.2.840.113549.1.1.1";
        pub.key = bytes_of(external);
        CFRelease(external);
        CFRelease(public_key);
    }
    ~RsaPair() { if (priv) CFRelease(priv); }
    std::vector<u8> sign(SecKeyAlgorithm algorithm, const std::vector<u8>& input) const {
        CFDataRef in = CFDataCreate(nullptr, input.data(), static_cast<CFIndex>(input.size()));
        CFDataRef sig = SecKeyCreateSignature(priv, algorithm, in, nullptr);
        CFRelease(in);
        auto out = bytes_of(sig);
        CFRelease(sig);
        return out;
    }
};

std::vector<u8> sha1(const std::vector<u8>& message) {
    std::vector<u8> d(CC_SHA1_DIGEST_LENGTH);
    CC_SHA1(message.data(), static_cast<CC_LONG>(message.size()), d.data());
    return d;
}

}  // namespace

TEST(Crypt32BareDigestTest, LegacyCountersignatureFormNeedsTheOptIn) {
    RsaPair key;
    ASSERT_NE(key.priv, nullptr);
    const std::vector<u8> message{0x31, 0x03, 0x02, 0x01, 0x05};
    const auto bare = key.sign(kSecKeyAlgorithmRSASignatureDigestPKCS1v15Raw, sha1(message));
    EXPECT_FALSE(verify_message_signature(key.pub, "SHA1", message, bare));
    EXPECT_TRUE(verify_message_signature(key.pub, "SHA1", message, bare, true));
    std::vector<u8> other = message;
    other.back() ^= 1;
    EXPECT_FALSE(verify_message_signature(key.pub, "SHA1", other, bare, true));
}

TEST(Crypt32BareDigestTest, DigestInfoSignaturesVerifyEitherWay) {
    RsaPair key;
    ASSERT_NE(key.priv, nullptr);
    const std::vector<u8> message{0x31, 0x03, 0x02, 0x01, 0x07};
    const auto normal = key.sign(kSecKeyAlgorithmRSASignatureMessagePKCS1v15SHA1, message);
    EXPECT_TRUE(verify_message_signature(key.pub, "SHA1", message, normal));
    EXPECT_TRUE(verify_message_signature(key.pub, "SHA1", message, normal, true));
}
