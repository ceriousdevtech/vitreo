// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_rsa.cpp
/// @brief bcrypt.dll RSA providers: RSA and RSA_SIGN (and their
/// pseudo-handles) - key pairs, every RSA key blob, PKCS #1 v1.5 / PSS
/// signatures, PKCS #1 v1.5 / OAEP / raw encryption.
///
/// Contract: Microsoft Learn (BCryptOpenAlgorithmProvider,
/// BCryptGenerateKeyPair, BCryptFinalizeKeyPair, BCryptImportKeyPair,
/// BCryptExportKey, BCryptSignHash, BCryptVerifySignature, BCryptEncrypt,
/// BCryptDecrypt, BCRYPT_RSAKEY_BLOB, BCRYPT_PKCS1/PSS/OAEP_PADDING_INFO,
/// "Base Provider Key BLOBs"), RFC 8017 for the paddings, Windows SDK
/// bcrypt.h / wincrypt.h (rsa_contract.inc, generated), and every status,
/// size rule, ordering and byte measured by tools/oracle_probe/
/// bcrypt_rsa_probe.c on Windows 11 x64 and x86
/// (tests/oracle_data/bcrypt_rsa_probe{64,32}.expected,
/// bcrypt_rsa_probe.crash{64,32}.expected).
///
/// The RSA private-key primitive and key generation for 1024..4096-bit keys
/// are the macOS Security framework (SecKeyCreateWithData /
/// SecKeyCreateRandomKey, kSecKeyAlgorithmRSAEncryptionRaw). Security's
/// padded algorithms cannot express what CNG asks for (a PKCS #1 signature
/// without DigestInfo, PSS salts other than the hash length, OAEP labels,
/// MD2/MD4/SHA-3 hashes, Windows' partial outputs), so the paddings are
/// RFC 8017 over the raw primitive. The public primitive, private keys
/// Security refuses, and key sizes it cannot generate use bcrypt_bignum.

#include "bcrypt.hpp"
#include "bcrypt_bignum.hpp"
#include "bcrypt_common.hpp"
#include "bcrypt_digest.hpp"
#include "winapi/core/marshaler.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline bcrypt {

namespace {
#include "rsa_contract.inc"

using namespace bcrypt_common;
using bcrypt_bignum::BigNum;
using bcrypt_digest::DigestId;

constexpr u32 kSuccess = RSA_STATUS_SUCCESS;
constexpr u32 kUnsuccessful = RSA_STATUS_UNSUCCESSFUL;
constexpr u32 kAccessViolation = RSA_STATUS_ACCESS_VIOLATION;
constexpr u32 kInvalidHandle = RSA_STATUS_INVALID_HANDLE;
constexpr u32 kInvalidParameter = RSA_STATUS_INVALID_PARAMETER;
constexpr u32 kBufferTooSmall = RSA_STATUS_BUFFER_TOO_SMALL;
constexpr u32 kNotSupported = RSA_STATUS_NOT_SUPPORTED;
constexpr u32 kInvalidSignature = RSA_STATUS_INVALID_SIGNATURE;
constexpr u32 kInvalidBufferSize = RSA_STATUS_INVALID_BUFFER_SIZE;

// KeyLengths: 512..16384 step 8 (probe alg.KeyLengths; Learn's "multiple
// of 64" is wrong - gen.520/568/1000/1032 succeed).
constexpr u32 kMinBits = 512, kMaxBits = 16384, kBitStep = 8;
// A blob's BitLength must be 256..16384 (NTE_NOT_SUPPORTED otherwise) and
// its modulus value at least 256 bits (STATUS_INVALID_BUFFER_SIZE).
constexpr u32 kMinBlobBits = 256;
constexpr usize kRsaKeyBlobHeader = 24;  // BCRYPT_RSAKEY_BLOB
constexpr usize kCapiHeader = 20;        // BLOBHEADER + RSAPUBKEY

bool valid_key_length(u32 bits) { return bits >= kMinBits && bits <= kMaxBits && bits % kBitStep == 0; }

// -----------------------------------------------------------------------------
// Numbers
// -----------------------------------------------------------------------------

std::vector<u8> strip(const u8* p, usize n) {
    usize i = 0;
    while (i < n && p[i] == 0) ++i;
    return std::vector<u8>(p + i, p + n);
}
std::vector<u8> strip(const std::vector<u8>& v) { return strip(v.data(), v.size()); }

usize bit_length(const std::vector<u8>& be) {
    for (usize i = 0; i < be.size(); ++i)
        if (be[i]) {
            usize bits = (be.size() - i) * 8;
            for (u8 top = 0x80; (be[i] & top) == 0; top >>= 1) --bits;
            return bits;
        }
    return 0;
}

/// Big-endian, left-padded to exactly `size` bytes (value must fit).
std::vector<u8> pad_be(const std::vector<u8>& v, usize size) {
    const std::vector<u8> s = strip(v);
    std::vector<u8> out(size, 0);
    if (s.size() <= size) std::copy(s.begin(), s.end(), out.end() - static_cast<std::ptrdiff_t>(s.size()));
    return out;
}

BigNum big(const std::vector<u8>& v) { return BigNum::from_be(v); }
std::vector<u8> minimal(const BigNum& v) { return strip(v.to_be((v.bit_length() + 7) / 8)); }

u64 to_u64(const std::vector<u8>& be) {
    u64 v = 0;
    for (u8 b : strip(be)) v = (v << 8) | b;
    return v;
}

int compare_be(const std::vector<u8>& a, const std::vector<u8>& b) {
    return bcrypt_bignum::compare(big(a), big(b));
}

// -----------------------------------------------------------------------------
// DER (PKCS #1 RSAPrivateKey, the Security framework's key representation)
// -----------------------------------------------------------------------------

void der_length(std::vector<u8>& out, usize n) {
    if (n < 0x80) {
        out.push_back(static_cast<u8>(n));
        return;
    }
    std::vector<u8> bytes;
    for (usize v = n; v; v >>= 8) bytes.insert(bytes.begin(), static_cast<u8>(v));
    out.push_back(static_cast<u8>(0x80 | bytes.size()));
    append(out, bytes);
}

void der_integer(std::vector<u8>& out, const std::vector<u8>& be) {
    std::vector<u8> v = strip(be);
    if (v.empty() || (v[0] & 0x80)) v.insert(v.begin(), 0);
    out.push_back(0x02);
    der_length(out, v.size());
    append(out, v);
}

std::vector<u8> der_private_key(const BcryptManager::RsaKeyContext& k) {
    std::vector<u8> body;
    der_integer(body, {});
    for (const std::vector<u8>* v : {&k.n, &k.e, &k.d, &k.p, &k.q, &k.dp, &k.dq, &k.qinv}) der_integer(body, *v);
    std::vector<u8> out{0x30};
    der_length(out, body.size());
    append(out, body);
    return out;
}

/// The INTEGERs of a DER SEQUENCE, big-endian without sign octets.
std::optional<std::vector<std::vector<u8>>> der_integers(const std::vector<u8>& der) {
    usize at = 0;
    auto length = [&](usize& out) -> bool {
        if (at >= der.size()) return false;
        const u8 b = der[at++];
        if (b < 0x80) {
            out = b;
            return true;
        }
        usize n = b & 0x7f;
        if (n == 0 || n > 4 || at + n > der.size()) return false;
        out = 0;
        while (n--) out = (out << 8) | der[at++];
        return true;
    };
    usize total = 0;
    if (der.empty() || der[at++] != 0x30 || !length(total) || at + total != der.size()) return std::nullopt;
    std::vector<std::vector<u8>> out;
    while (at < der.size()) {
        usize n = 0;
        if (der[at++] != 0x02 || !length(n) || at + n > der.size()) return std::nullopt;
        out.push_back(strip(der.data() + at, n));
        at += n;
    }
    return out;
}

// -----------------------------------------------------------------------------
// Security framework glue
// -----------------------------------------------------------------------------

struct CfDeleter {
    void operator()(const void* r) const {
        if (r) CFRelease(r);
    }
};
template <class T>
using CfPtr = std::unique_ptr<std::remove_pointer_t<T>, CfDeleter>;

std::vector<u8> cf_bytes(CFDataRef d) {
    const u8* p = CFDataGetBytePtr(d);
    return std::vector<u8>(p, p + CFDataGetLength(d));
}

std::shared_ptr<const void> host_private_key(const BcryptManager::RsaKeyContext& k) {
    const std::vector<u8> der = der_private_key(k);
    CfPtr<CFDataRef> data(CFDataCreate(nullptr, der.data(), static_cast<CFIndex>(der.size())));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass};
    const void* values[] = {kSecAttrKeyTypeRSA, kSecAttrKeyClassPrivate};
    CfPtr<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks));
    SecKeyRef key = SecKeyCreateWithData(data.get(), attrs.get(), nullptr);
    if (!key) return nullptr;
    return std::shared_ptr<const void>(key, CfDeleter{});
}

/// RSA public primitive: input^e mod n as k bytes. `input` < n.
std::vector<u8> public_op(const BcryptManager::RsaKeyContext& k, const std::vector<u8>& input) {
    return bcrypt_bignum::pow_mod(big(input), big(k.e), big(k.n)).to_be(k.n.size());
}

/// RSA private primitive: input^d mod n as k bytes, or nullopt when the
/// key's components are inconsistent (the result does not encrypt back to
/// the input; Windows then returns STATUS_UNSUCCESSFUL, probe x.badp/x.badn).
std::optional<std::vector<u8>> private_op(BcryptManager::RsaKeyContext& k, const std::vector<u8>& input) {
    const usize size = k.n.size();
    std::vector<u8> out;
    if (!k.host_private) k.host_private = host_private_key(k);
    if (k.host_private) {
        const std::vector<u8> in = pad_be(input, size);
        CfPtr<CFDataRef> data(CFDataCreate(nullptr, in.data(), static_cast<CFIndex>(in.size())));
        CfPtr<CFDataRef> result(SecKeyCreateDecryptedData(static_cast<SecKeyRef>(const_cast<void*>(k.host_private.get())),
                                                          kSecKeyAlgorithmRSAEncryptionRaw, data.get(), nullptr));
        if (result) out = pad_be(cf_bytes(result.get()), size);
    }
    if (out.empty()) {
        // CRT (RFC 8017 5.1.2) for keys the Security framework refuses.
        const BigNum c = big(input), p = big(k.p), q = big(k.q);
        if (!p.is_odd() || !q.is_odd()) return std::nullopt;
        const BigNum m1 = bcrypt_bignum::pow_mod(c, big(k.dp), p);
        const BigNum m2 = bcrypt_bignum::pow_mod(c, big(k.dq), q);
        const BigNum m2p = bcrypt_bignum::mod(m2, p);
        const BigNum diff = bcrypt_bignum::compare(m1, m2p) >= 0 ? bcrypt_bignum::sub(m1, m2p)
                                                                : bcrypt_bignum::sub(bcrypt_bignum::add(m1, p), m2p);
        const BigNum h = bcrypt_bignum::mod(bcrypt_bignum::mul(big(k.qinv), diff), p);
        out = bcrypt_bignum::add(m2, bcrypt_bignum::mul(h, q)).to_be(size);
    }
    if (bcrypt_bignum::compare(bcrypt_bignum::pow_mod(big(out), big(k.e), big(k.n)), big(input)) != 0)
        return std::nullopt;
    return out;
}

/// d, dp, dq, qinv from e, p, q (Windows derives them on import and exports
/// d = e^-1 mod (p-1)(q-1); probe fk.*.priv.export.RSAFULLPRIVATEBLOB).
bool derive_private(BcryptManager::RsaKeyContext& k) {
    const BigNum p = big(k.p), q = big(k.q);
    if (p.bit_length() < 2 || q.bit_length() < 2 || k.e.size() > 8) return false;
    const BigNum p1 = bcrypt_bignum::sub_u64(p, 1), q1 = bcrypt_bignum::sub_u64(q, 1);
    const auto d = bcrypt_bignum::mod_inverse_u64(to_u64(k.e), bcrypt_bignum::mul(p1, q1));
    const auto qinv = bcrypt_bignum::mod_inverse_odd(q, p);
    if (!d || !qinv) return false;
    k.d = minimal(*d);
    k.dp = minimal(bcrypt_bignum::mod(*d, p1));
    k.dq = minimal(bcrypt_bignum::mod(*d, q1));
    k.qinv = minimal(*qinv);
    k.host_private.reset();
    return true;
}

/// A random prime of exactly `bits` bits (top two bits set, so the product
/// of two has the sum of their lengths) with gcd(e, p - 1) = 1.
BigNum random_prime(usize bits, u64 e) {
    const int rounds = bits >= 1024 ? 5 : bits >= 512 ? 8 : 16;
    for (;;) {
        BigNum c = bcrypt_bignum::random_bits(bits);
        c.limbs.resize((bits + 63) / 64, 0);
        c.limbs[(bits - 1) / 64] |= u64(1) << ((bits - 1) % 64);
        c.limbs[(bits - 2) / 64] |= u64(1) << ((bits - 2) % 64);
        c.limbs[0] |= 1;
        for (int step = 0; step < 4096 && c.bit_length() == bits; ++step, c = bcrypt_bignum::add_u64(c, 2)) {
            if (bcrypt_bignum::mod_u64(bcrypt_bignum::sub_u64(c, 1), e) == 0) continue;
            if (bcrypt_bignum::is_probable_prime(c, rounds)) return c;
        }
    }
}

/// A fresh key pair of exactly `bits` bits, e = 65537.
bool generate(u32 bits, BcryptManager::RsaKeyContext& k) {
    if (bits >= 1024 && bits <= 4096) {
        int size = static_cast<int>(bits);
        CfPtr<CFNumberRef> number(CFNumberCreate(nullptr, kCFNumberIntType, &size));
        const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
        const void* values[] = {kSecAttrKeyTypeRSA, number.get()};
        CfPtr<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks));
        CfPtr<SecKeyRef> key(SecKeyCreateRandomKey(attrs.get(), nullptr));
        CfPtr<CFDataRef> rep(key ? SecKeyCopyExternalRepresentation(key.get(), nullptr) : nullptr);
        if (rep) {
            const auto ints = der_integers(cf_bytes(rep.get()));
            if (ints && ints->size() == 9 && bit_length((*ints)[1]) == bits) {
                k.n = (*ints)[1];
                k.e = (*ints)[2];
                k.p = (*ints)[4];
                k.q = (*ints)[5];
                if (derive_private(k)) return true;
            }
        }
    }
    constexpr u64 e = 65537;
    const usize pbits = (bits + 1) / 2, qbits = bits - pbits;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const BigNum p = random_prime(pbits, e), q = random_prime(qbits, e);
        if (bcrypt_bignum::compare(p, q) == 0) continue;
        const BigNum n = bcrypt_bignum::mul(p, q);
        if (n.bit_length() != bits) continue;
        k.n = minimal(n);
        k.e = minimal(BigNum::from_u64(e));
        k.p = minimal(p);
        k.q = minimal(q);
        if (derive_private(k)) return true;
    }
    return false;
}

// -----------------------------------------------------------------------------
// Paddings (RFC 8017)
// -----------------------------------------------------------------------------

const RsaDigestInfo* digest_info(std::u16string_view name) {
    for (const RsaDigestInfo& d : kRsaDigestInfos)
        if (equals(name, d.cng_name)) return &d;
    return nullptr;
}

std::vector<u8> random_vector(usize n) {
    std::vector<u8> v(n);
    bcrypt_bignum::random_bytes(v.data(), n);
    return v;
}

/// MGF1 (RFC 8017 B.2.1).
std::vector<u8> mgf1(DigestId h, const std::vector<u8>& seed, usize length) {
    std::vector<u8> out;
    for (u32 counter = 0; out.size() < length; ++counter) {
        std::vector<u8> block = seed;
        append(block, le32(__builtin_bswap32(counter)));
        append(out, bcrypt_digest::hash(h, block));
    }
    out.resize(length);
    return out;
}

/// EMSA-PKCS1-v1_5 (RFC 8017 9.2) over T = DigestInfo || H, or over H alone
/// when the caller passes no hash algorithm.
std::vector<u8> emsa_pkcs1(const std::vector<u8>& t, usize k) {
    std::vector<u8> em(k, 0xff);
    em[0] = 0;
    em[1] = 1;
    em[k - t.size() - 1] = 0;
    std::copy(t.begin(), t.end(), em.end() - static_cast<std::ptrdiff_t>(t.size()));
    return em;
}

/// EMSA-PSS-ENCODE (RFC 8017 9.1.1); emBits = modBits - 1.
std::vector<u8> emsa_pss_encode(DigestId h, const std::vector<u8>& mhash, usize salt_len, usize em_bits) {
    const usize hlen = bcrypt_digest::digest_size(h), em_len = (em_bits + 7) / 8;
    const std::vector<u8> salt = random_vector(salt_len);
    std::vector<u8> mp(8, 0);
    append(mp, mhash);
    append(mp, salt);
    const std::vector<u8> hh = bcrypt_digest::hash(h, mp);
    std::vector<u8> db(em_len - salt_len - hlen - 2, 0);
    db.push_back(1);
    append(db, salt);
    const std::vector<u8> mask = mgf1(h, hh, db.size());
    for (usize i = 0; i < db.size(); ++i) db[i] ^= mask[i];
    db[0] &= static_cast<u8>(0xff >> (8 * em_len - em_bits));
    append(db, hh);
    db.push_back(0xbc);
    return db;
}

/// EMSA-PSS-VERIFY (RFC 8017 9.1.2).
bool emsa_pss_verify(DigestId h, const std::vector<u8>& mhash, const std::vector<u8>& em_full, usize salt_len,
                     usize em_bits) {
    const usize hlen = bcrypt_digest::digest_size(h), em_len = (em_bits + 7) / 8;
    if (em_full.size() < em_len) return false;
    // EM is the low emLen bytes of the k-byte representative; any byte above
    // must be zero.
    for (usize i = 0; i + em_len < em_full.size(); ++i)
        if (em_full[i]) return false;
    const std::vector<u8> em(em_full.end() - static_cast<std::ptrdiff_t>(em_len), em_full.end());
    if (em_len < hlen + salt_len + 2 || em.back() != 0xbc) return false;
    const usize db_len = em_len - hlen - 1;
    std::vector<u8> db(em.begin(), em.begin() + static_cast<std::ptrdiff_t>(db_len));
    const std::vector<u8> hh(em.begin() + static_cast<std::ptrdiff_t>(db_len), em.end() - 1);
    const u8 top_mask = static_cast<u8>(0xff << (8 - (8 * em_len - em_bits)));
    if (8 * em_len != em_bits && (db[0] & top_mask)) return false;
    const std::vector<u8> mask = mgf1(h, hh, db_len);
    for (usize i = 0; i < db_len; ++i) db[i] ^= mask[i];
    db[0] &= static_cast<u8>(0xff >> (8 * em_len - em_bits));
    const usize ps = em_len - hlen - salt_len - 2;
    for (usize i = 0; i < ps; ++i)
        if (db[i]) return false;
    if (db[ps] != 1) return false;
    std::vector<u8> mp(8, 0);
    append(mp, mhash);
    mp.insert(mp.end(), db.end() - static_cast<std::ptrdiff_t>(salt_len), db.end());
    return bcrypt_digest::hash(h, mp) == hh;
}

/// EME-OAEP encoding (RFC 8017 7.1.1 step 2).
std::vector<u8> eme_oaep_encode(DigestId h, const std::vector<u8>& msg, const std::vector<u8>& label, usize k) {
    const usize hlen = bcrypt_digest::digest_size(h);
    std::vector<u8> db = bcrypt_digest::hash(h, label);
    db.resize(k - msg.size() - hlen - 2, 0);  // lHash || PS
    db.push_back(1);
    append(db, msg);
    const std::vector<u8> seed = random_vector(hlen);
    const std::vector<u8> db_mask = mgf1(h, seed, db.size());
    for (usize i = 0; i < db.size(); ++i) db[i] ^= db_mask[i];
    std::vector<u8> masked_seed = seed;
    const std::vector<u8> seed_mask = mgf1(h, db, hlen);
    for (usize i = 0; i < hlen; ++i) masked_seed[i] ^= seed_mask[i];
    std::vector<u8> em{0};
    append(em, masked_seed);
    append(em, db);
    return em;
}

/// EME-OAEP decoding (RFC 8017 7.1.2 step 3).
std::optional<std::vector<u8>> eme_oaep_decode(DigestId h, const std::vector<u8>& em, const std::vector<u8>& label) {
    const usize hlen = bcrypt_digest::digest_size(h), k = em.size();
    if (k < 2 * hlen + 2) return std::nullopt;
    std::vector<u8> seed(em.begin() + 1, em.begin() + 1 + static_cast<std::ptrdiff_t>(hlen));
    std::vector<u8> db(em.begin() + 1 + static_cast<std::ptrdiff_t>(hlen), em.end());
    const std::vector<u8> seed_mask = mgf1(h, db, hlen);
    for (usize i = 0; i < hlen; ++i) seed[i] ^= seed_mask[i];
    const std::vector<u8> db_mask = mgf1(h, seed, db.size());
    for (usize i = 0; i < db.size(); ++i) db[i] ^= db_mask[i];
    const std::vector<u8> lhash = bcrypt_digest::hash(h, label);
    bool ok = em[0] == 0 && std::equal(lhash.begin(), lhash.end(), db.begin());
    usize at = hlen;
    while (at < db.size() && db[at] == 0) ++at;
    ok = ok && at < db.size() && db[at] == 1;
    if (!ok) return std::nullopt;
    return std::vector<u8>(db.begin() + static_cast<std::ptrdiff_t>(at + 1), db.end());
}

/// EME-PKCS1-v1_5 encoding (RFC 8017 7.2.1 step 2): nonzero random PS.
std::vector<u8> eme_pkcs1_encode(const std::vector<u8>& msg, usize k) {
    std::vector<u8> em{0, 2};
    while (em.size() < k - msg.size() - 1) {
        u8 b = 0;
        while (b == 0) bcrypt_bignum::random_bytes(&b, 1);
        em.push_back(b);
    }
    em.push_back(0);
    append(em, msg);
    return em;
}

std::optional<std::vector<u8>> eme_pkcs1_decode(const std::vector<u8>& em) {
    if (em.size() < 11 || em[0] != 0 || em[1] != 2) return std::nullopt;
    usize at = 2;
    while (at < em.size() && em[at] != 0) ++at;
    if (at >= em.size() || at < 10) return std::nullopt;
    return std::vector<u8>(em.begin() + static_cast<std::ptrdiff_t>(at + 1), em.end());
}

// -----------------------------------------------------------------------------
// Blobs
// -----------------------------------------------------------------------------

enum class BlobKind { Public, Private, Full, LegacyPublic, LegacyPrivate, Unknown };

BlobKind blob_kind(std::u16string_view t) {
    if (equals(t, BCRYPT_RSAPUBLIC_BLOB_W) || equals(t, BCRYPT_PUBLIC_KEY_BLOB_W)) return BlobKind::Public;
    if (equals(t, BCRYPT_RSAPRIVATE_BLOB_W) || equals(t, BCRYPT_PRIVATE_KEY_BLOB_W)) return BlobKind::Private;
    if (equals(t, BCRYPT_RSAFULLPRIVATE_BLOB_W)) return BlobKind::Full;
    if (equals(t, LEGACY_RSAPUBLIC_BLOB_W)) return BlobKind::LegacyPublic;
    if (equals(t, LEGACY_RSAPRIVATE_BLOB_W)) return BlobKind::LegacyPrivate;
    return BlobKind::Unknown;
}

void put_le32(std::vector<u8>& out, u32 v) { append(out, le32(v)); }

std::vector<u8> to_le(const std::vector<u8>& be, usize size) {
    std::vector<u8> v = pad_be(be, size);
    std::reverse(v.begin(), v.end());
    return v;
}

std::vector<u8> from_le(const u8* p, usize size) {
    std::vector<u8> v(p, p + size);
    std::reverse(v.begin(), v.end());
    return strip(v);
}

std::vector<u8> rsa_blob(const BcryptManager::RsaKeyContext& k, BlobKind kind) {
    const bool priv = kind != BlobKind::Public;
    const usize nb = k.n.size(), pb = k.p.size(), qb = k.q.size();
    std::vector<u8> out;
    put_le32(out, kind == BlobKind::Public ? BCRYPT_RSAPUBLIC_MAGIC
                  : kind == BlobKind::Private ? BCRYPT_RSAPRIVATE_MAGIC
                                              : BCRYPT_RSAFULLPRIVATE_MAGIC);
    put_le32(out, k.bits);
    put_le32(out, static_cast<u32>(k.e.size()));
    put_le32(out, static_cast<u32>(nb));
    put_le32(out, priv ? static_cast<u32>(pb) : 0);
    put_le32(out, priv ? static_cast<u32>(qb) : 0);
    append(out, k.e);
    append(out, k.n);
    if (priv) {
        append(out, k.p);
        append(out, k.q);
    }
    if (kind == BlobKind::Full) {
        append(out, pad_be(k.dp, pb));
        append(out, pad_be(k.dq, qb));
        append(out, pad_be(k.qinv, pb));
        append(out, pad_be(k.d, nb));
    }
    return out;
}

/// PUBLICKEYSTRUC + RSAPUBKEY ("Base Provider Key BLOBs"); Windows writes
/// bType, CUR_BLOB_VERSION, reserved 0, CALG_RSA_KEYX for every RSA key
/// (probe *.export.CAPI*.head).
std::vector<u8> capi_header(u8 type, u32 magic, u32 bitlen, u32 pubexp) {
    std::vector<u8> out{type, static_cast<u8>(RSA_CUR_BLOB_VERSION), 0, 0};
    put_le32(out, RSA_CALG_RSA_KEYX);
    put_le32(out, magic);
    put_le32(out, bitlen);
    put_le32(out, pubexp);
    return out;
}

/// The value of an output-pointer argument a size has to be written to.
bool write_u32(Marshaler& m, GuestAddr at, u32 v) { return at != 0 && m.memory().write_u32(at, v).is_ok(); }

} // namespace

// =============================================================================
// Providers
// =============================================================================

std::optional<BcryptManager::AlgorithmContext> BcryptManager::rsa_pseudo_alg(u32 handle) {
    if (handle != BCRYPT_RSA_ALG_HANDLE && handle != BCRYPT_RSA_SIGN_ALG_HANDLE) return std::nullopt;
    AlgorithmContext c{};
    c.alg = AlgType::RSA;
    c.rsa_sign = handle == BCRYPT_RSA_SIGN_ALG_HANDLE;
    return c;
}

bool BcryptManager::is_rsa_key(u32 handle) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return rsa_keys_.contains(handle);
}

std::optional<u32> BcryptManager::rsa_open_algorithm_provider(Marshaler& m, GuestAddr ph_algorithm,
                                                              const std::u16string& name, u32 flags) {
    const bool sign = ascii_iequals(name, BCRYPT_RSA_SIGN_ALGORITHM_W);
    if (!sign && !ascii_iequals(name, BCRYPT_RSA_ALGORITHM_W)) return std::nullopt;
    // Probe open.*: any flag (HMAC, BCRYPT_PROV_DISPATCH, 2) is
    // STATUS_INVALID_PARAMETER, also before the name's case is looked at
    // (y.open.lower.*); a name matching only case-insensitively is
    // STATUS_NOT_SUPPORTED.
    if (flags != 0) return kInvalidParameter;
    if (!equals(name, sign ? BCRYPT_RSA_SIGN_ALGORITHM_W : BCRYPT_RSA_ALGORITHM_W)) return kNotSupported;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    AlgorithmContext ctx{};
    ctx.alg = AlgType::RSA;
    ctx.rsa_sign = sign;
    const u32 handle = next_alg_handle_++;
    algorithm_contexts_.emplace(handle, ctx);
    if (m.write_ptr(ph_algorithm, handle).is_err()) {
        algorithm_contexts_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

// =============================================================================
// Properties
// =============================================================================

std::optional<u32> BcryptManager::rsa_get_property(Marshaler& m, u32 h, GuestAddr psz_property,
                                                   GuestAddr pb_output, u32 cb_output, GuestAddr pcb_result,
                                                   u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto alg = lookup_alg(h);
    const bool alg_rsa = alg && alg->alg == AlgType::RSA;
    auto key = rsa_keys_.find(h);
    if (!alg_rsa && key == rsa_keys_.end()) return std::nullopt;
    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    // Probe x.getprop.*flag1, y.getprop.*nullpcb: *pcbResult untouched.
    if (!name_ok || flags != 0 || pcb_result == 0) return kInvalidParameter;
    const usize ptr_size = m.cpu_is_64bit() ? 8 : 4;
    std::vector<u8> value;
    auto pointer = [&](u64 v) {
        for (usize i = 0; i < ptr_size; ++i) value.push_back(static_cast<u8>(v >> (8 * i)));
    };
    if (alg_rsa) {
        // Probe alg.* / sign.* / pseudo.*: everything else is
        // STATUS_NOT_SUPPORTED with *pcbResult untouched.
        if (equals(prop, BCRYPT_KEY_LENGTHS_W)) {
            value = le32(kMinBits);
            append(value, le32(kMaxBits));
            append(value, le32(kBitStep));
        } else if (equals(prop, BCRYPT_ALGORITHM_NAME_W)) {
            value = u16_bytes(widen(alg->rsa_sign ? BCRYPT_RSA_SIGN_ALGORITHM_W : BCRYPT_RSA_ALGORITHM_W));
        } else if (equals(prop, BCRYPT_PADDING_SCHEMES_W)) {
            value = le32(alg->rsa_sign ? (BCRYPT_SUPPORTED_PAD_PKCS1_SIG | BCRYPT_SUPPORTED_PAD_PSS)
                                       : (BCRYPT_SUPPORTED_PAD_PKCS1_ENC | BCRYPT_SUPPORTED_PAD_PKCS1_SIG |
                                          BCRYPT_SUPPORTED_PAD_OAEP | BCRYPT_SUPPORTED_PAD_PSS));
        } else if (equals(prop, BCRYPT_PRIMITIVE_TYPE_W)) {
            value = le32(alg->rsa_sign ? BCRYPT_SIGNATURE_INTERFACE : BCRYPT_ASYMMETRIC_ENCRYPTION_INTERFACE);
        } else if (equals(prop, BCRYPT_PROVIDER_HANDLE_W)) {
            pointer(h);
        } else {
            return kNotSupported;
        }
    } else {
        const RsaKeyContext& k = key->second;
        // Probe *.key.*, y.un.*: the same answers before BCryptFinalizeKeyPair,
        // from the requested length.
        const u32 block = k.finalized ? static_cast<u32>(k.n.size()) : (k.bits + 7) / 8;
        if (equals(prop, BCRYPT_ALGORITHM_NAME_W)) {
            value = u16_bytes(widen(k.sign_only ? BCRYPT_RSA_SIGN_ALGORITHM_W : BCRYPT_RSA_ALGORITHM_W));
        } else if (equals(prop, BCRYPT_KEY_LENGTH_W) || equals(prop, BCRYPT_KEY_STRENGTH_W) ||
                   equals(prop, BCRYPT_PUBLIC_KEY_LENGTH_W)) {
            value = le32(k.bits);
        } else if (equals(prop, BCRYPT_BLOCK_LENGTH_W) || equals(prop, BCRYPT_SIGNATURE_LENGTH_W)) {
            value = le32(block);
        } else if (equals(prop, BCRYPT_PROVIDER_HANDLE_W)) {
            pointer(k.provider);
        } else {
            return kNotSupported;
        }
    }
    return put_property(m, value, pb_output, cb_output, pcb_result, kInvalidParameter, kBufferTooSmall);
}

std::optional<u32> BcryptManager::rsa_set_property(Marshaler& m, u32 h, GuestAddr psz_property,
                                                   GuestAddr pb_input, u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto alg = algorithm_contexts_.find(h);
    const bool alg_rsa = alg != algorithm_contexts_.end() && alg->second.alg == AlgType::RSA;
    auto key = rsa_keys_.find(h);
    if (!alg_rsa && key == rsa_keys_.end()) return std::nullopt;  // pseudo-handles: generic ACCESS_DENIED
    if (flags != 0) return kInvalidParameter;
    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    if (!name_ok) return kInvalidParameter;
    // Probe alg.set.*: an RSA provider has no writable property.
    if (alg_rsa) return kInvalidHandle;
    if (!equals(prop, BCRYPT_KEY_LENGTH_W)) return kNotSupported;  // x.set.blocklength / bogus
    if (cb_input != 4) return kInvalidParameter;                    // x.setkl.*.cb3 / cb8
    const auto value = m.memory().read_u32(pb_input);
    if (value.is_err()) {
        // Probe crash 26: Windows reads pbInput unchecked.
        (void)m.raise_access_violation(false, pb_input);
        return kAccessViolation;
    }
    const u32 bits = value.value();
    if (!valid_key_length(bits)) return kInvalidParameter;  // x.setkl.513 / 256
    // Probe x.setkl.*, y.final.setkl: the length a later BCryptFinalizeKeyPair
    // generates, or - on a finalized or imported key - the reported
    // KeyLength and exported BitLength (the modulus is unchanged).
    key->second.bits = bits;
    return kSuccess;
}

// =============================================================================
// Key pairs
// =============================================================================

std::optional<u32> BcryptManager::rsa_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                                        u32 length, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto alg = lookup_alg(h_algorithm);
    if (!alg || alg->alg != AlgType::RSA) return std::nullopt;
    if (flags != 0 || ph_key == 0 || !valid_key_length(length)) return kInvalidParameter;  // gen.*, crash 0
    RsaKeyContext k;
    k.provider = h_algorithm;
    k.sign_only = alg->rsa_sign;
    k.bits = length;
    const u32 handle = next_key_handle_++;
    rsa_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        rsa_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

std::optional<u32> BcryptManager::rsa_finalize_key_pair(u32 h_key, u32 flags) {
    std::unique_lock<std::recursive_mutex> lock(mutex_);
    auto it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return std::nullopt;
    if (flags != 0) return kInvalidParameter;           // final.flag1, y.final.imported.flag1
    if (it->second.finalized) return kInvalidHandle;     // final.again, crash 19/20
    const u32 bits = it->second.bits;
    // Large keys take a while: generate without holding the provider lock.
    lock.unlock();
    RsaKeyContext fresh;
    const bool ok = generate(bits, fresh);
    lock.lock();
    it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return kInvalidHandle;
    if (!ok) return kUnsuccessful;
    RsaKeyContext& k = it->second;
    if (k.finalized) return kInvalidHandle;
    k.e = std::move(fresh.e);
    k.n = std::move(fresh.n);
    k.p = std::move(fresh.p);
    k.q = std::move(fresh.q);
    k.d = std::move(fresh.d);
    k.dp = std::move(fresh.dp);
    k.dq = std::move(fresh.dq);
    k.qinv = std::move(fresh.qinv);
    k.has_private = true;
    k.finalized = true;
    return kSuccess;
}

std::optional<u32> BcryptManager::rsa_export_key(Marshaler& m, u32 h_key, u32 h_export_key,
                                                 GuestAddr psz_blob_type, GuestAddr pb_output, u32 cb_output,
                                                 GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return std::nullopt;
    const RsaKeyContext& k = it->second;
    // Probe *.pre.export, crash 11, m.export.*: *pcbResult untouched on
    // every failure before the size is known.
    if (!k.finalized || h_export_key != 0) return kInvalidHandle;
    if (flags != 0 || psz_blob_type == 0 || pcb_result == 0) return kInvalidParameter;
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const BlobKind kind = blob_kind(type);
    if (kind == BlobKind::Unknown) return kNotSupported;
    const bool priv = kind == BlobKind::Private || kind == BlobKind::Full || kind == BlobKind::LegacyPrivate;
    if (priv && !k.has_private) return kInvalidParameter;  // fk.*.pub.export.*PRIVATE*
    std::vector<u8> blob;
    u32 required = 0;
    u32 too_small = kBufferTooSmall;
    if (kind == BlobKind::LegacyPublic || kind == BlobKind::LegacyPrivate) {
        too_small = RSA_NTE_BUFFER_TOO_SMALL;
        if (k.e.size() > 4) return RSA_NTE_NOT_SUPPORTED;  // y.e5.capipub: RSAPUBKEY.pubexp is a DWORD
        const u32 pubexp = static_cast<u32>(to_u64(k.e));
        const usize nb = k.n.size();
        if (kind == BlobKind::LegacyPublic) {
            // bitlen is the block length in bits (y.b2048.capipub, y.a256.capipub).
            blob = capi_header(static_cast<u8>(RSA_PUBLICKEYBLOB), BCRYPT_RSAPUBLIC_MAGIC, static_cast<u32>(8 * nb),
                               pubexp);
            append(blob, to_le(k.n, nb));
            required = static_cast<u32>(blob.size());
        } else {
            // bitlen/8 modulus and d bytes, bitlen/16 bytes for the five CRT
            // values: keys whose sizes do not fit that layout are
            // NTE_NOT_SUPPORTED (fk.R640U, y.priv.b2048). The size Windows
            // asks for is 20 + 9 * (bitlen/16 rounded up), the size it
            // writes 20 + 2 * bitlen/8 + 5 * bitlen/16 (fk.R1000: 587 / 585).
            const usize hb = (k.bits + 15) / 16;
            if (nb != (k.bits + 7) / 8 || k.p.size() != hb || k.q.size() != hb) return RSA_NTE_NOT_SUPPORTED;
            blob = capi_header(static_cast<u8>(RSA_PRIVATEKEYBLOB), BCRYPT_RSAPRIVATE_MAGIC, k.bits, pubexp);
            append(blob, to_le(k.n, nb));
            append(blob, to_le(k.p, hb));
            append(blob, to_le(k.q, hb));
            append(blob, to_le(k.dp, hb));
            append(blob, to_le(k.dq, hb));
            append(blob, to_le(k.qinv, hb));
            append(blob, to_le(k.d, nb));
            required = static_cast<u32>(kCapiHeader + 9 * hb);
        }
    } else {
        blob = rsa_blob(k, kind);
        required = static_cast<u32>(blob.size());
    }
    if (pb_output == 0) return write_u32(m, pcb_result, required) ? kSuccess : kInvalidParameter;
    if (cb_output < required) return write_u32(m, pcb_result, required) ? too_small : kInvalidParameter;
    if (!write_u32(m, pcb_result, static_cast<u32>(blob.size()))) return kInvalidParameter;
    return write_guest(m, pb_output, blob) ? kSuccess : kInvalidParameter;
}

namespace {

/// Shared tail of every RSA key import: BitLength and modulus rules,
/// exponent limit, private-key derivation and validation. `bits` is the
/// blob's BitLength, `n_field` the modulus bytes as stored (cbModulus).
u32 finish_import(BcryptManager::RsaKeyContext& k, u32 bits, const std::vector<u8>& n_field, bool priv,
                  bool validate) {
    // Probe x.pubbits.*: BitLength outside 256..16384 is NTE_NOT_SUPPORTED.
    if (bits < kMinBlobBits || bits > kMaxBits) return RSA_NTE_NOT_SUPPORTED;
    const usize a = bit_length(n_field), cb = n_field.size();
    // Probe x.pubbits.*, x.abits.*, x.a16*: a BitLength that rounds to
    // cbModulus bytes is kept and may not be shorter than the modulus
    // (1017..1023 for a 1024-bit modulus are STATUS_INVALID_PARAMETER);
    // any other BitLength becomes max(BitLength, 8 * cbModulus).
    if ((bits + 7) / 8 == cb) {
        if (a > bits) return kInvalidParameter;
    } else {
        bits = std::max<u32>(bits, static_cast<u32>(8 * cb));
    }
    if (a < kMinBlobBits) return kInvalidBufferSize;  // x.abits.255, ie.pub.n.zero
    if (k.e.size() > 8) return kUnsuccessful;         // x.e65bits: exponents above 2^64 - 1
    k.bits = bits;
    k.n = strip(n_field);
    k.finalized = true;
    if (!priv) return kSuccess;
    k.has_private = true;
    // Probe ie.priv.e*, x.priv.e3.nokeyval, ie.priv.cbprime*.0: an exponent
    // without an inverse mod (p-1)(q-1) or an empty prime is refused even
    // with BCRYPT_NO_KEY_VALIDATION.
    if (k.p.empty() || k.q.empty() || !derive_private(k)) return kInvalidParameter;
    if (validate && bcrypt_bignum::compare(bcrypt_bignum::mul(big(k.p), big(k.q)), big(k.n)) != 0)
        return kInvalidParameter;  // ie.priv.badp / badn
    return kSuccess;
}

} // namespace

std::optional<u32> BcryptManager::rsa_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                                      GuestAddr psz_blob_type, GuestAddr ph_key,
                                                      GuestAddr pb_input, u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto alg = lookup_alg(h_algorithm);
    if (!alg || alg->alg != AlgType::RSA) return std::nullopt;
    if (h_import_key != 0) return kInvalidHandle;  // ie.pub.importkey
    // Probe y.imp.flag1.*: flags are checked before the blob type.
    if (flags & ~BCRYPT_NO_KEY_VALIDATION) return kInvalidParameter;
    if (psz_blob_type == 0 || ph_key == 0) return kInvalidParameter;  // ie.pub.nulltype, crash 1
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const BlobKind kind = blob_kind(type);
    // ie.pub.as.legacy, ie.lpub.*: LEGACY_RSAPUBLIC_BLOB does not import.
    if (kind == BlobKind::Unknown || kind == BlobKind::LegacyPublic) return kNotSupported;
    std::vector<u8> in;
    if (!read_guest(m, pb_input, cb_input, in) || (pb_input == 0 && cb_input != 0)) {
        (void)m.raise_access_violation(false, pb_input);  // crash 23
        return kAccessViolation;
    }
    const bool validate = (flags & BCRYPT_NO_KEY_VALIDATION) == 0;
    RsaKeyContext k;
    k.provider = h_algorithm;
    k.sign_only = alg->rsa_sign;
    u32 bits = 0;
    std::vector<u8> n_field;
    bool priv = false;
    if (kind == BlobKind::LegacyPrivate) {
        // PUBLICKEYSTRUC {PRIVATEKEYBLOB, CUR_BLOB_VERSION, 0, CALG_RSA_KEYX
        // or CALG_RSA_SIGN} + RSAPUBKEY {"RSA2", bitlen, pubexp}, then
        // little-endian n, p, q, dp, dq, qinv, d (ie.lpriv.*, y.lpriv.*;
        // dp, dq, qinv and d are not read).
        if (in.size() < kCapiHeader || in[0] != RSA_PRIVATEKEYBLOB || in[1] != RSA_CUR_BLOB_VERSION ||
            in[2] != 0 || in[3] != 0)
            return RSA_NTE_BAD_DATA;
        const u32 alg_id = rd32(in.data() + 4);
        if ((alg_id != RSA_CALG_RSA_KEYX && alg_id != RSA_CALG_RSA_SIGN) || rd32(in.data() + 8) != BCRYPT_RSAPRIVATE_MAGIC)
            return RSA_NTE_BAD_DATA;
        bits = rd32(in.data() + 12);
        const usize nb = (u64(bits) + 7) / 8, hb = (u64(bits) + 15) / 16;
        if (in.size() < kCapiHeader + 9 * hb) return RSA_NTE_BAD_DATA;  // y.lpriv.short20, ie.lpriv.bits
        k.e = minimal(BigNum::from_u64(rd32(in.data() + 16)));
        const u8* body = in.data() + kCapiHeader;
        n_field = from_le(body, nb);
        n_field.insert(n_field.begin(), nb - n_field.size(), 0);
        k.p = from_le(body + nb, hb);
        k.q = from_le(body + nb + hb, hb);
        priv = true;
    } else {
        if (in.size() < kRsaKeyBlobHeader) return RSA_NTE_BAD_DATA;
        const u32 magic = rd32(in.data());
        const u32 want = kind == BlobKind::Public ? BCRYPT_RSAPUBLIC_MAGIC
                         : kind == BlobKind::Private ? BCRYPT_RSAPRIVATE_MAGIC
                                                     : BCRYPT_RSAFULLPRIVATE_MAGIC;
        if (magic != want) return RSA_NTE_BAD_DATA;  // ie.*.magic.*, ie.*.as.*
        bits = rd32(in.data() + 4);
        const u64 eb = rd32(in.data() + 8), nb = rd32(in.data() + 12);
        const u64 pb = rd32(in.data() + 16), qb = rd32(in.data() + 20);
        priv = kind != BlobKind::Public;
        u64 total = kRsaKeyBlobHeader + eb + nb;
        if (!priv) {
            // ie.pub.cbprime*, y.pub.withprime*, ie.pub.extra.*: exactly
            // header + exponent + modulus, no primes.
            if (pb != 0 || qb != 0 || in.size() != total) return RSA_NTE_BAD_DATA;
        } else {
            total += pb + qb;
            if (kind == BlobKind::Full) total += 2 * pb + qb + nb;
            if (in.size() < total) return RSA_NTE_BAD_DATA;  // trailing bytes are allowed (ie.priv.extra.1)
        }
        const u8* at = in.data() + kRsaKeyBlobHeader;
        k.e = strip(at, eb);
        at += eb;
        n_field.assign(at, at + nb);
        at += nb;
        if (priv) {
            k.p = strip(at, pb);
            k.q = strip(at + pb, qb);
            // A full blob's dp, dq, qinv and d are recomputed (ie.full.bad*).
        }
    }
    const u32 rc = finish_import(k, bits, n_field, priv, validate);
    if (rc != kSuccess) return rc;
    const u32 handle = next_key_handle_++;
    rsa_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        rsa_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

u32 BcryptManager::import_rsa_public_key(std::span<const u8> modulus, std::span<const u8> exponent, u32* status) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    RsaKeyContext k;
    k.provider = BCRYPT_RSA_ALG_HANDLE;
    k.e = strip(exponent.data(), exponent.size());
    const std::vector<u8> n_field = strip(modulus.data(), modulus.size());
    // As a BCRYPT_RSAPUBLIC_BLOB with BitLength = the modulus' bit length.
    const u32 rc = finish_import(k, static_cast<u32>(bit_length(n_field)), n_field, false, true);
    if (status) *status = rc;
    if (rc != kSuccess) return 0;
    const u32 handle = next_key_handle_++;
    rsa_keys_.emplace(handle, std::move(k));
    return handle;
}

// =============================================================================
// Signatures
// =============================================================================

namespace {

struct PaddingInfo {
    bool alg_present = false;   // pszAlgId != NULL
    std::u16string alg;
    u32 salt = 0;               // BCRYPT_PSS_PADDING_INFO.cbSalt
    std::vector<u8> label;      // BCRYPT_OAEP_PADDING_INFO label
};

enum class InfoKind { Pkcs1, Pss, Oaep };

/// Reads BCRYPT_PKCS1/PSS/OAEP_PADDING_INFO with the guest's pointer size.
/// false: a pointer in it faulted (an access violation was raised).
bool read_padding_info(Marshaler& m, GuestAddr at, InfoKind kind, PaddingInfo& out) {
    const usize ptr = m.cpu_is_64bit() ? 8 : 4;
    auto fault = [&](GuestAddr where) {
        (void)m.raise_access_violation(false, where);
        return false;
    };
    const auto alg = m.read_ptr(at);
    if (alg.is_err()) return fault(at);
    if (alg.value() != 0) {
        bool ok = false;
        out.alg = read_name(m, static_cast<GuestAddr>(alg.value()), ok);
        if (!ok) return fault(static_cast<GuestAddr>(alg.value()));
        out.alg_present = true;
    }
    if (kind == InfoKind::Pss) {
        const auto salt = m.memory().read_u32(at + ptr);
        if (salt.is_err()) return fault(at + ptr);
        out.salt = salt.value();
    } else if (kind == InfoKind::Oaep) {
        const auto label = m.read_ptr(at + ptr);
        const auto size = m.memory().read_u32(at + 2 * ptr);
        if (label.is_err() || size.is_err()) return fault(at + ptr);
        // y.oaep crash 25: a NULL pbLabel with cbLabel != 0 faults.
        if (size.value() != 0 && !read_guest(m, static_cast<GuestAddr>(label.value()), size.value(), out.label))
            return fault(static_cast<GuestAddr>(label.value()));
    }
    return true;
}

std::optional<DigestId> pss_digest(const PaddingInfo& info) {
    if (!info.alg_present) return std::nullopt;
    return bcrypt_digest::digest_from_cng_name(info.alg);
}

} // namespace

std::optional<u32> BcryptManager::rsa_sign_hash(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                                GuestAddr pb_input, u32 cb_input, GuestAddr pb_output,
                                                u32 cb_output, GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return std::nullopt;
    RsaKeyContext& k = it->second;
    if (!k.finalized) {
        // *.pre.sign: an RSA_SIGN key reports a size of 0 first.
        if (k.sign_only) (void)write_u32(m, pcb_result, 0);
        return kInvalidHandle;
    }
    // Probe s.none / s.oaep / s.*optoid / s.flag*: only 0, PKCS1, PSS and
    // PKCS1|PSS (PKCS1 wins, x.sign.pkcs1pss) pass; the rest report 0 bytes.
    if (flags & ~(BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PSS)) {
        (void)write_u32(m, pcb_result, 0);
        return kInvalidParameter;
    }
    const usize size = k.n.size();
    if (!write_u32(m, pcb_result, static_cast<u32>(size))) return kInvalidParameter;  // crash 2, 3
    if (pb_output == 0) return kSuccess;          // s.*size: nothing else is validated
    if (cb_output < size) return kBufferTooSmall;  // s.short, s.zero
    if (flags == 0 || p_padding_info == 0) return kInvalidParameter;  // s.flags0, s.pkcs1.nopad, crash 21
    if (pb_input == 0) return kInvalidParameter;   // y.sign.bogus.nullin: before the algorithm
    const bool pkcs1 = (flags & BCRYPT_PAD_PKCS1) != 0;
    PaddingInfo info;
    if (!read_padding_info(m, p_padding_info, pkcs1 ? InfoKind::Pkcs1 : InfoKind::Pss, info)) return kAccessViolation;
    std::vector<u8> in;
    if (!read_guest(m, pb_input, cb_input, in)) {
        (void)m.raise_access_violation(false, pb_input);
        return kAccessViolation;
    }
    std::vector<u8> em;
    if (pkcs1) {
        std::vector<u8> t;
        if (info.alg_present) {
            const RsaDigestInfo* di = digest_info(info.alg);
            if (!di) return kNotSupported;                     // s*.pkcs1.Bogus/sha256/AES/empty/RSA
            if (!k.has_private) return kInvalidParameter;      // s.pub (y.sign.pub.bogus: after the name)
            if (cb_input != di->hash_size) return kInvalidParameter;  // *.short / *.long
            t.assign(di->prefix, di->prefix + di->size);
        } else if (!k.has_private) {
            return kInvalidParameter;
        }
        append(t, in);
        if (cb_input == 0 || t.size() + 11 > size) return kInvalidParameter;  // s.null.0 / 118, s512 SHA384
        em = emsa_pkcs1(t, size);
    } else {
        // PSS: any hash length but 0 (x.pss.in*); an unknown or NULL
        // algorithm is STATUS_INVALID_PARAMETER (pss.null.*, pss.Bogus.*).
        const auto h = pss_digest(info);
        if (!h || cb_input == 0 || !k.has_private) return kInvalidParameter;
        const usize em_bits = bit_length(k.n) - 1, em_len = (em_bits + 7) / 8;
        const usize hlen = bcrypt_digest::digest_size(*h);
        if (em_len < hlen + 2 || info.salt > em_len - hlen - 2) return kInvalidParameter;  // pss.*.95
        em = pad_be(emsa_pss_encode(*h, in, info.salt, em_bits), size);
    }
    const auto sig = private_op(k, em);
    if (!sig) return kUnsuccessful;  // x.badp.sign / x.badn.sign: inconsistent key
    return write_guest(m, pb_output, *sig) ? kSuccess : kInvalidParameter;
}

std::optional<u32> BcryptManager::rsa_verify_signature(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                                       GuestAddr pb_hash, u32 cb_hash, GuestAddr pb_signature,
                                                       u32 cb_signature, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return std::nullopt;
    const RsaKeyContext& k = it->second;
    if (!k.finalized) return kInvalidHandle;  // crash 10
    // Probe v.*: PKCS1 or BCRYPT_PAD_PKCS1_OPTIONAL_HASH_OID selects PKCS #1
    // (also with PSS: v.pkcs1pss, x.verify.pssoptoid); PSS alone selects PSS.
    if ((flags & ~(BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PSS | BCRYPT_PAD_PKCS1_OPTIONAL_HASH_OID)) != 0 || flags == 0)
        return kInvalidParameter;
    const bool pkcs1 = (flags & (BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PKCS1_OPTIONAL_HASH_OID)) != 0;
    const bool optional_oid = (flags & BCRYPT_PAD_PKCS1_OPTIONAL_HASH_OID) != 0;
    if (p_padding_info == 0 || pb_hash == 0 || cb_hash == 0 || pb_signature == 0) return kInvalidParameter;
    const usize size = k.n.size();
    if (cb_signature < size) return kInvalidParameter;  // v.sig127, v.sig0, vpss.*.sig127
    PaddingInfo info;
    if (!read_padding_info(m, p_padding_info, pkcs1 ? InfoKind::Pkcs1 : InfoKind::Pss, info)) return kAccessViolation;
    std::vector<u8> hash, sig;
    if (!read_guest(m, pb_hash, cb_hash, hash) || !read_guest(m, pb_signature, std::min<usize>(cb_signature, size), sig)) {
        (void)m.raise_access_violation(false, pb_hash);
        return kAccessViolation;
    }
    if (pkcs1) {
        const RsaDigestInfo* di = nullptr;
        if (info.alg_present) {
            di = digest_info(info.alg);
            if (!di) return kNotSupported;                                 // v.bogusalg
            if (cb_hash != di->hash_size) return kInvalidParameter;        // v.hash31, v.wrongalg.*.len32
        } else if (cb_hash + 11 > size) {
            return kInvalidParameter;                                      // y.v.null.118
        }
        if (cb_signature > size) return kInvalidSignature;                 // v.sig129, x.verify.pkcs1.in*
        if (compare_be(sig, k.n) >= 0) return kInvalidParameter;           // v.n, v.ff, v.flip.first
        const std::vector<u8> em = public_op(k, sig);
        std::vector<u8> t;
        if (di) t.assign(di->prefix, di->prefix + di->size);
        append(t, hash);
        if (t.size() + 11 <= size && em == emsa_pkcs1(t, size)) return kSuccess;
        // OPTIONAL_HASH_OID also accepts the same hash without DigestInfo
        // (v.optoid.on.nulloid); a NULL pszAlgId never matches a DigestInfo
        // (v.nulloid.on.oid, v.optoid.null.on.oid).
        if (optional_oid && di && hash.size() + 11 <= size && em == emsa_pkcs1(hash, size)) return kSuccess;
        return kInvalidSignature;
    }
    const auto h = pss_digest(info);
    if (!h) return kInvalidParameter;                         // x.verify.pss.bogus, vpss.*.nullalg
    if (info.salt > size) return kInvalidParameter;           // x.verify.pss.salt129 (128: a mismatch)
    if (cb_signature != size) return kInvalidParameter;       // x.verify.pss.in129
    if (compare_be(sig, k.n) >= 0) return kInvalidParameter;  // x.verify.pss.n
    const std::vector<u8> em = public_op(k, sig);
    return emsa_pss_verify(*h, hash, em, info.salt, bit_length(k.n) - 1) ? kSuccess : kInvalidSignature;
}

// =============================================================================
// Encryption
// =============================================================================

std::optional<u32> BcryptManager::rsa_crypt(Marshaler& m, bool encrypt, u32 h_key, GuestAddr pb_input,
                                            u32 cb_input, GuestAddr pb_padding_info, GuestAddr pb_output,
                                            u32 cb_output, GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = rsa_keys_.find(h_key);
    if (it == rsa_keys_.end()) return std::nullopt;
    RsaKeyContext& k = it->second;
    // Probe e.signkey, y.signkey.*: RSA_SIGN keys cannot encrypt or decrypt.
    if (k.sign_only) return kNotSupported;
    if (!k.finalized) return kInvalidHandle;  // crash 8, 9
    constexpr u32 kPadMask = BCRYPT_PAD_NONE | BCRYPT_PAD_PKCS1 | BCRYPT_PAD_OAEP;
    if (flags & ~kPadMask) {
        (void)write_u32(m, pcb_result, 0);  // e.pss, e.flag*, x.dec.pss*
        return kInvalidParameter;
    }
    const usize size = k.n.size();
    // NONE, then PKCS1, then OAEP (x.dec.nonepkcs1, x.enc.pkcs1oaep,
    // y.enc.nonepkcs1); BCryptDecrypt treats no flag as NONE (d.flags0).
    const bool none = (flags & BCRYPT_PAD_NONE) != 0 || (!encrypt && flags == 0);
    const bool pkcs1 = !none && (flags & BCRYPT_PAD_PKCS1) != 0;
    std::vector<u8> in;
    auto read_input = [&](usize n) -> bool {
        if (read_guest(m, pb_input, n, in)) return true;
        (void)m.raise_access_violation(false, pb_input);
        return false;
    };

    if (encrypt) {
        // e.*: the block size is reported, then nothing is validated for a
        // size query (e.pkcs1.118.size, e.oaep.*.max+1.size, e.flags0.size).
        if (!write_u32(m, pcb_result, static_cast<u32>(size))) return kInvalidParameter;  // crash 4, 13
        if (pb_output == 0) return kSuccess;
        if (cb_output < size) return kBufferTooSmall;
        if (flags == 0 || pb_input == 0) return kInvalidParameter;  // e.flags0, crash 16
        std::vector<u8> em;
        if (none) {
            if (cb_input < size) return kInvalidParameter;  // e.none.16 / 127 / 0
            if (!read_input(size)) return kAccessViolation;  // only the first k bytes count (e.none.129)
            if (compare_be(in, k.n) >= 0) return kInvalidParameter;
            em = in;
        } else if (pkcs1) {
            if (cb_input + 11 > size) return kInvalidParameter;  // e.pkcs1.118
            if (!read_input(cb_input)) return kAccessViolation;
            em = eme_pkcs1_encode(in, size);
        } else {
            if (pb_padding_info == 0) return kInvalidParameter;  // e.oaep.nopad, crash 18
            PaddingInfo info;
            if (!read_padding_info(m, pb_padding_info, InfoKind::Oaep, info)) return kAccessViolation;
            const auto h = pss_digest(info);
            if (!h) return kInvalidParameter;  // e.oaep.null / Bogus / sha1
            const usize hlen = bcrypt_digest::digest_size(*h);
            if (size < 2 * hlen + 2 || cb_input > size - 2 * hlen - 2) return kInvalidParameter;  // *.max+1, SHA512
            if (!read_input(cb_input)) return kAccessViolation;
            em = eme_oaep_encode(*h, in, info.label, size);
        }
        return write_guest(m, pb_output, public_op(k, em)) ? kSuccess : kInvalidParameter;
    }

    // BCryptDecrypt.
    auto fail0 = [&](u32 status) {
        (void)write_u32(m, pcb_result, 0);
        return status;
    };
    if (cb_input < size || pb_input == 0) return fail0(kInvalidParameter);  // d.*.in127, y.dec.none.in16.size, crash 17
    if (none) {
        if (!write_u32(m, pcb_result, static_cast<u32>(size))) return kInvalidParameter;
        if (pb_output == 0) return kSuccess;              // y.dec.none.pub.size
        if (!k.has_private) return kInvalidParameter;     // d.none.pub
        if (cb_output < size) return kInvalidParameter;   // d.none.out127, y.dec.none.out0
        if (!read_input(size)) return kAccessViolation;   // x.dec.none.in*: the first k bytes
        if (compare_be(in, k.n) >= 0) return kInvalidParameter;  // d.none.n
        const auto out = private_op(k, in);
        if (!out) return kUnsuccessful;                   // x.badp.decnone
        return write_guest(m, pb_output, *out) ? kSuccess : kInvalidParameter;
    }
    PaddingInfo info;
    std::optional<DigestId> h;
    if (!pkcs1) {
        if (pb_padding_info == 0) return fail0(kInvalidParameter);  // d.oaep.sha1.nopad
        if (!read_padding_info(m, pb_padding_info, InfoKind::Oaep, info)) return kAccessViolation;
        h = pss_digest(info);
        if (!h) return fail0(kInvalidParameter);  // d.oaep.nullalg, y.dec.oaep.bogus.size
    }
    if (!k.has_private) return fail0(kInvalidParameter);  // d.pkcs1.pub(.size), d.oaep.pub
    if (!read_input(size)) return kAccessViolation;
    if (compare_be(in, k.n) >= 0) return fail0(kInvalidParameter);  // d.pkcs1.n / ff
    // The size query decrypts too (d.pkcs1.size reports the plaintext size).
    const auto em = private_op(k, in);
    if (!em) return fail0(kUnsuccessful);  // x.badp.decpkcs1
    const auto msg = pkcs1 ? eme_pkcs1_decode(*em) : eme_oaep_decode(*h, *em, info.label);
    if (!msg) return fail0(kInvalidParameter);  // d.pkcs1.flip / zero, d.oaep.flip, *.wronglabel
    if (!write_u32(m, pcb_result, static_cast<u32>(msg->size()))) return kInvalidParameter;
    if (pb_output == 0) return kSuccess;
    if (cb_output < msg->size()) {
        // x.dec.pkcs1.out*: PKCS #1 writes the first cbOutput bytes; OAEP
        // writes nothing (x.dec.oaep.out*).
        if (pkcs1 && cb_output != 0)
            (void)write_guest(m, pb_output, std::vector<u8>(msg->begin(), msg->begin() + cb_output));
        return kBufferTooSmall;
    }
    return write_guest(m, pb_output, *msg) ? kSuccess : kInvalidParameter;
}

} // namespace vitreo::winapi::bcrypt
