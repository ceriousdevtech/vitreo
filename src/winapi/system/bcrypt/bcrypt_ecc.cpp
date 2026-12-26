// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_ecc.cpp
/// @brief bcrypt.dll elliptic-curve providers: ECDH_P256/P384/P521, ECDH,
/// ECDSA_P256/P384/P521, ECDSA - key pairs, ECC key blobs, secret agreement,
/// every BCryptDeriveKey KDF, ECDSA signatures.
///
/// Contract: Microsoft Learn (BCryptGenerateKeyPair, BCryptFinalizeKeyPair,
/// BCryptExportKey, BCryptImportKeyPair, BCryptSecretAgreement,
/// BCryptDeriveKey, BCryptSignHash, BCryptVerifySignature, BCRYPT_ECCKEY_BLOB,
/// BCRYPT_ECCFULLKEY_BLOB, CNG Property Identifiers), Windows SDK bcrypt.h
/// (ecc_contract.inc, generated), and every status, size, layout, ordering
/// and byte measured by tools/oracle_probe/bcrypt_ecdh_probe.c on Windows 11
/// x64 and x86 (bcrypt_ecdh_probe{,.x86,.crash}.expected).
///
/// Curve arithmetic is the macOS Security framework (SecKey EC keys) for
/// NIST P-256/P-384/P-521. The other 42 named curves Windows' generic ECDH
/// and ECDSA providers accept fail loudly at BCryptSetProperty.

#include "bcrypt.hpp"
#include "bcrypt_common.hpp"
#include "bcrypt_digest.hpp"
#include "bcrypt_ecc_host.hpp"
#include "bcrypt_kdf.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline bcrypt {

namespace {
#include "ecc_contract.inc"

using namespace bcrypt_common;
using bcrypt_digest::DigestId;

constexpr u32 kSuccess = ECC_STATUS_SUCCESS;
constexpr u32 kUnsuccessful = ECC_STATUS_UNSUCCESSFUL;
constexpr u32 kAccessViolation = ECC_STATUS_ACCESS_VIOLATION;
constexpr u32 kInvalidHandle = ECC_STATUS_INVALID_HANDLE;
constexpr u32 kInvalidParameter = ECC_STATUS_INVALID_PARAMETER;
constexpr u32 kBufferTooSmall = ECC_STATUS_BUFFER_TOO_SMALL;
constexpr u32 kIntegerOverflow = ECC_STATUS_INTEGER_OVERFLOW;
constexpr u32 kNotSupported = ECC_STATUS_NOT_SUPPORTED;
constexpr u32 kInvalidSignature = ECC_STATUS_INVALID_SIGNATURE;

// -----------------------------------------------------------------------------
// Curves
// -----------------------------------------------------------------------------

struct Curve {
    u32 bytes;   // field and subgroup-order size
    u32 bits;    // key length reported by Windows (521 for P-521)
    const u8* params;
    usize params_size;  // BCRYPT_ECC_PARAMETER_HEADER + p,a,b,Gx,Gy,n,h
    const u8* order;
    const u8* prime;
    const u8* a;
    const u8* b;
    std::string_view name;          // BCRYPT_ECC_CURVE_NISTP*
    std::string_view ecdh_alg, ecdsa_alg;
    u32 dh_pub, dh_priv, ds_pub, ds_priv;
    const u8* gx() const { return params + 28 + 3 * bytes; }
    const u8* gy() const { return params + 28 + 4 * bytes; }
};

const Curve kCurves[3] = {
    {kEccP256Bytes, kEccP256Bits, kEccP256Parameters, sizeof(kEccP256Parameters), kEccP256Order,
     kEccP256Prime, kEccP256A, kEccP256B, BCRYPT_ECC_CURVE_NISTP256_W, BCRYPT_ECDH_P256_ALGORITHM_W,
     BCRYPT_ECDSA_P256_ALGORITHM_W, BCRYPT_ECDH_PUBLIC_P256_MAGIC, BCRYPT_ECDH_PRIVATE_P256_MAGIC,
     BCRYPT_ECDSA_PUBLIC_P256_MAGIC, BCRYPT_ECDSA_PRIVATE_P256_MAGIC},
    {kEccP384Bytes, kEccP384Bits, kEccP384Parameters, sizeof(kEccP384Parameters), kEccP384Order,
     kEccP384Prime, kEccP384A, kEccP384B, BCRYPT_ECC_CURVE_NISTP384_W, BCRYPT_ECDH_P384_ALGORITHM_W,
     BCRYPT_ECDSA_P384_ALGORITHM_W, BCRYPT_ECDH_PUBLIC_P384_MAGIC, BCRYPT_ECDH_PRIVATE_P384_MAGIC,
     BCRYPT_ECDSA_PUBLIC_P384_MAGIC, BCRYPT_ECDSA_PRIVATE_P384_MAGIC},
    {kEccP521Bytes, kEccP521Bits, kEccP521Parameters, sizeof(kEccP521Parameters), kEccP521Order,
     kEccP521Prime, kEccP521A, kEccP521B, BCRYPT_ECC_CURVE_NISTP521_W, BCRYPT_ECDH_P521_ALGORITHM_W,
     BCRYPT_ECDSA_P521_ALGORITHM_W, BCRYPT_ECDH_PUBLIC_P521_MAGIC, BCRYPT_ECDH_PRIVATE_P521_MAGIC,
     BCRYPT_ECDSA_PUBLIC_P521_MAGIC, BCRYPT_ECDSA_PRIVATE_P521_MAGIC},
};

/// SP800-56A concat hash per curve (Learn: "ECDH P-256 uses SHA256, ECDH
/// P-384 uses SHA384"; P-521 measured as SHA512 by its 64-byte size query).
constexpr DigestId kConcatDigest[3] = {DigestId::SHA256, DigestId::SHA384, DigestId::SHA512};

/// Curve index for a BCRYPT_ECC_CURVE_* name Vitreo implements, compared
/// case-insensitively like Windows ("nistp256", "NISTP384" accepted; probe).
i32 curve_from_name(std::u16string_view n) {
    if (ascii_iequals(n, BCRYPT_ECC_CURVE_NISTP256_W) || ascii_iequals(n, BCRYPT_ECC_CURVE_SECP256R1_W) ||
        ascii_iequals(n, BCRYPT_ECC_CURVE_X962P256V1_W))
        return 0;
    if (ascii_iequals(n, BCRYPT_ECC_CURVE_NISTP384_W) || ascii_iequals(n, BCRYPT_ECC_CURVE_SECP384R1_W)) return 1;
    if (ascii_iequals(n, BCRYPT_ECC_CURVE_NISTP521_W) || ascii_iequals(n, BCRYPT_ECC_CURVE_SECP521R1_W)) return 2;
    return -1;
}

int compare_be(const u8* a, const u8* b, usize n) { return std::memcmp(a, b, n); }

// -----------------------------------------------------------------------------
// Minimal modular arithmetic: only for recovering Y from X when a private
// blob carries a zero public point (Windows derives the public key then;
// probe imp.priv.zeroxy). NIST P-256/384/521 primes are 3 mod 4, so
// sqrt(z) = z^((p+1)/4).
// -----------------------------------------------------------------------------

using Limbs = std::vector<u32>;  // little-endian 32-bit limbs

Limbs from_be(const u8* p, usize n, usize limbs) {
    Limbs r(limbs, 0);
    for (usize i = 0; i < n; ++i) {
        const usize bit = (n - 1 - i) * 8;
        r[bit / 32] |= u32(p[i]) << (bit % 32);
    }
    return r;
}

std::vector<u8> to_be(const Limbs& a, usize n) {
    std::vector<u8> r(n);
    for (usize i = 0; i < n; ++i) {
        const usize bit = (n - 1 - i) * 8;
        r[i] = bit / 32 < a.size() ? static_cast<u8>(a[bit / 32] >> (bit % 32)) : 0;
    }
    return r;
}

int cmp(const Limbs& a, const Limbs& b) {
    for (usize i = a.size(); i-- > 0;) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

void sub_in(Limbs& a, const Limbs& b) {
    u64 borrow = 0;
    for (usize i = 0; i < a.size(); ++i) {
        const u64 d = u64(a[i]) - b[i] - borrow;
        a[i] = static_cast<u32>(d);
        borrow = (d >> 63) & 1;
    }
}

Limbs mulmod(const Limbs& a, const Limbs& b, const Limbs& p) {
    const usize n = p.size();
    std::vector<u32> prod(2 * n, 0);
    for (usize i = 0; i < n; ++i) {
        u64 carry = 0;
        for (usize j = 0; j < n; ++j) {
            const u64 t = u64(a[i]) * b[j] + prod[i + j] + carry;
            prod[i + j] = static_cast<u32>(t);
            carry = t >> 32;
        }
        prod[i + n] = static_cast<u32>(carry);
    }
    Limbs r(n + 1, 0), pp(p);
    pp.push_back(0);
    for (usize bit = 2 * n * 32; bit-- > 0;) {
        u32 carry = (prod[bit / 32] >> (bit % 32)) & 1;
        for (usize i = 0; i < r.size(); ++i) {
            const u32 next = r[i] >> 31;
            r[i] = (r[i] << 1) | carry;
            carry = next;
        }
        if (cmp(r, pp) >= 0) sub_in(r, pp);
    }
    r.pop_back();
    return r;
}

Limbs addmod(const Limbs& a, const Limbs& b, const Limbs& p) {
    Limbs r(a.size() + 1, 0), pp(p);
    pp.push_back(0);
    u64 carry = 0;
    for (usize i = 0; i < a.size(); ++i) {
        const u64 t = u64(a[i]) + b[i] + carry;
        r[i] = static_cast<u32>(t);
        carry = t >> 32;
    }
    r[a.size()] = static_cast<u32>(carry);
    if (cmp(r, pp) >= 0) sub_in(r, pp);
    r.pop_back();
    return r;
}

std::optional<std::vector<u8>> recover_y(const Curve& c, const std::vector<u8>& x) {
    const usize limbs = (c.bytes + 3) / 4;
    const Limbs p = from_be(c.prime, c.bytes, limbs);
    const Limbs xv = from_be(x.data(), c.bytes, limbs);
    const Limbs av = from_be(c.a, c.bytes, limbs);
    const Limbs bv = from_be(c.b, c.bytes, limbs);
    const Limbs rhs = addmod(addmod(mulmod(mulmod(xv, xv, p), xv, p), mulmod(av, xv, p), p), bv, p);
    // e = (p + 1) / 4
    Limbs e(p);
    u64 carry = 1;
    for (usize i = 0; i < e.size() && carry; ++i) {
        const u64 t = u64(e[i]) + carry;
        e[i] = static_cast<u32>(t);
        carry = t >> 32;
    }
    for (int s = 0; s < 2; ++s) {
        for (usize i = 0; i < e.size(); ++i)
            e[i] = (e[i] >> 1) | (i + 1 < e.size() ? (e[i + 1] << 31) : 0);
    }
    Limbs y(limbs, 0);
    y[0] = 1;
    for (usize bit = limbs * 32; bit-- > 0;) {
        y = mulmod(y, y, p);
        if ((e[bit / 32] >> (bit % 32)) & 1) y = mulmod(y, rhs, p);
    }
    if (cmp(mulmod(y, y, p), rhs) != 0) return std::nullopt;
    return to_be(y, c.bytes);
}

std::vector<u8> negate_y(const Curve& c, const std::vector<u8>& y) {
    const usize limbs = (c.bytes + 3) / 4;
    Limbs p = from_be(c.prime, c.bytes, limbs);
    sub_in(p, from_be(y.data(), c.bytes, limbs));
    return to_be(p, c.bytes);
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

CfPtr<SecKeyRef> make_key(const Curve& c, const std::vector<u8>& x, const std::vector<u8>& y,
                          const std::vector<u8>* d) {
    std::vector<u8> raw{0x04};
    append(raw, x);
    append(raw, y);
    if (d) append(raw, *d);
    CfPtr<CFDataRef> data(CFDataCreate(nullptr, raw.data(), static_cast<CFIndex>(raw.size())));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass};
    const void* values[] = {kSecAttrKeyTypeECSECPrimeRandom,
                            d ? kSecAttrKeyClassPrivate : kSecAttrKeyClassPublic};
    CfPtr<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks));
    (void)c;
    return CfPtr<SecKeyRef>(SecKeyCreateWithData(data.get(), attrs.get(), nullptr));
}

std::vector<u8> cf_bytes(CFDataRef d) {
    const u8* p = CFDataGetBytePtr(d);
    return std::vector<u8>(p, p + CFDataGetLength(d));
}

std::optional<std::vector<u8>> exchange(const Curve& c, const std::vector<u8>& x,
                                        const std::vector<u8>& y, const std::vector<u8>& d,
                                        const std::vector<u8>& px, const std::vector<u8>& py) {
    auto priv = make_key(c, x, y, &d);
    auto peer = make_key(c, px, py, nullptr);
    if (!priv || !peer) return std::nullopt;
    CfPtr<CFDictionaryRef> params(CFDictionaryCreate(nullptr, nullptr, nullptr, 0,
                                                     &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks));
    CfPtr<CFDataRef> z(SecKeyCopyKeyExchangeResult(priv.get(), kSecKeyAlgorithmECDHKeyExchangeStandard,
                                                   peer.get(), params.get(), nullptr));
    if (!z) return std::nullopt;
    auto out = cf_bytes(z.get());
    if (out.size() != c.bytes) return std::nullopt;
    return out;
}

/// DER ECDSA-Sig-Value <-> CNG r||s (each the curve size, big-endian).
std::optional<std::vector<u8>> der_to_raw(const std::vector<u8>& der, usize n) {
    usize i = 0;
    auto len = [&](usize& out) -> bool {
        if (i >= der.size()) return false;
        u8 b = der[i++];
        if (b < 0x80) {
            out = b;
            return true;
        }
        usize k = b & 0x7f;
        if (k == 0 || k > 2 || i + k > der.size()) return false;
        out = 0;
        while (k--) out = (out << 8) | der[i++];
        return true;
    };
    usize total = 0;
    if (i >= der.size() || der[i++] != 0x30 || !len(total) || i + total != der.size()) return std::nullopt;
    std::vector<u8> raw(2 * n, 0);
    for (int part = 0; part < 2; ++part) {
        usize l = 0;
        if (i >= der.size() || der[i++] != 0x02 || !len(l) || i + l > der.size()) return std::nullopt;
        const u8* v = der.data() + i;
        while (l > 0 && *v == 0) {
            ++v;
            --l;
        }
        if (l > n) return std::nullopt;
        std::memcpy(raw.data() + static_cast<usize>(part) * n + (n - l), v, l);
        i = static_cast<usize>(v - der.data()) + l;
    }
    return raw;
}

std::vector<u8> raw_to_der(const u8* rs, usize n) {
    auto integer = [&](const u8* v) {
        usize l = n;
        while (l > 1 && *v == 0) {
            ++v;
            --l;
        }
        std::vector<u8> out{0x02};
        const bool pad = (*v & 0x80) != 0;
        const usize body = l + (pad ? 1 : 0);
        if (body >= 0x80) out.push_back(0x81);
        out.push_back(static_cast<u8>(body));
        if (pad) out.push_back(0);
        append(out, v, l);
        return out;
    };
    std::vector<u8> body = integer(rs);
    append(body, integer(rs + n));
    std::vector<u8> out{0x30};
    if (body.size() >= 0x80) out.push_back(0x81);
    out.push_back(static_cast<u8>(body.size()));
    append(out, body);
    return out;
}

std::optional<std::vector<u8>> ecdsa_sign(const Curve& c, const std::vector<u8>& x,
                                          const std::vector<u8>& y, const std::vector<u8>& d,
                                          const std::vector<u8>& digest) {
    auto key = make_key(c, x, y, &d);
    if (!key) return std::nullopt;
    CfPtr<CFDataRef> in(CFDataCreate(nullptr, digest.data(), static_cast<CFIndex>(digest.size())));
    CfPtr<CFDataRef> sig(SecKeyCreateSignature(key.get(), kSecKeyAlgorithmECDSASignatureDigestX962,
                                               in.get(), nullptr));
    if (!sig) return std::nullopt;
    return der_to_raw(cf_bytes(sig.get()), c.bytes);
}

/// nullopt: the public key itself is unusable (not on the curve).
std::optional<bool> ecdsa_verify(const Curve& c, const std::vector<u8>& x, const std::vector<u8>& y,
                                 const std::vector<u8>& digest, const std::vector<u8>& rs) {
    auto key = make_key(c, x, y, nullptr);
    if (!key) return std::nullopt;
    const std::vector<u8> der = raw_to_der(rs.data(), c.bytes);
    CfPtr<CFDataRef> in(CFDataCreate(nullptr, digest.data(), static_cast<CFIndex>(digest.size())));
    CfPtr<CFDataRef> sig(CFDataCreate(nullptr, der.data(), static_cast<CFIndex>(der.size())));
    return SecKeyVerifySignature(key.get(), kSecKeyAlgorithmECDSASignatureDigestX962, in.get(),
                                 sig.get(), nullptr) != 0;
}

bool generate(const Curve& c, std::vector<u8>& x, std::vector<u8>& y, std::vector<u8>& d) {
    int bits = static_cast<int>(c.bits);
    CfPtr<CFNumberRef> size(CFNumberCreate(nullptr, kCFNumberIntType, &bits));
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
    const void* values[] = {kSecAttrKeyTypeECSECPrimeRandom, size.get()};
    CfPtr<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 2,
                                                    &kCFTypeDictionaryKeyCallBacks,
                                                    &kCFTypeDictionaryValueCallBacks));
    CfPtr<SecKeyRef> key(SecKeyCreateRandomKey(attrs.get(), nullptr));
    if (!key) return false;
    CfPtr<CFDataRef> rep(SecKeyCopyExternalRepresentation(key.get(), nullptr));
    if (!rep) return false;
    const auto raw = cf_bytes(rep.get());
    if (raw.size() != 1 + 3 * c.bytes || raw[0] != 0x04) return false;
    x.assign(raw.begin() + 1, raw.begin() + 1 + c.bytes);
    y.assign(raw.begin() + 1 + c.bytes, raw.begin() + 1 + 2 * c.bytes);
    d.assign(raw.begin() + 1 + 2 * c.bytes, raw.end());
    return true;
}

bool point_on_curve(const Curve& c, const std::vector<u8>& x, const std::vector<u8>& y) {
    return make_key(c, x, y, nullptr) != nullptr;
}

/// d in [1, n-1] and (X, Y) == d*G. Security accepts mismatched or
/// out-of-range private keys, so consistency is proven by a signature made
/// with d that verifies under (X, Y).
bool private_consistent(const Curve& c, const std::vector<u8>& x, const std::vector<u8>& y,
                        const std::vector<u8>& d) {
    std::vector<u8> probe(32, 0x5a);
    auto sig = ecdsa_sign(c, x, y, d, probe);
    if (!sig) return false;
    auto ok = ecdsa_verify(c, x, y, probe, *sig);
    return ok && *ok;
}

bool scalar_in_range(const Curve& c, const std::vector<u8>& d) {
    return !all_zero(d) && compare_be(d.data(), c.order, c.bytes) < 0;
}

/// Public key for d when the blob's X||Y is zero.
std::optional<std::pair<std::vector<u8>, std::vector<u8>>> derive_public(const Curve& c,
                                                                         const std::vector<u8>& d) {
    const std::vector<u8> gx(c.gx(), c.gx() + c.bytes), gy(c.gy(), c.gy() + c.bytes);
    auto x = exchange(c, gx, gy, d, gx, gy);  // x(d*G)
    if (!x) return std::nullopt;
    auto y = recover_y(c, *x);
    if (!y) return std::nullopt;
    if (private_consistent(c, *x, *y, d)) return std::make_pair(*x, *y);
    auto ny = negate_y(c, *y);
    if (private_consistent(c, *x, ny, d)) return std::make_pair(*x, ny);
    return std::nullopt;
}

// -----------------------------------------------------------------------------
// Blob layouts
// -----------------------------------------------------------------------------

constexpr usize kEccKeyBlobHeader = 8;       // BCRYPT_ECCKEY_BLOB
constexpr usize kEccFullKeyBlobHeader = 32;  // BCRYPT_ECCFULLKEY_BLOB

enum class BlobKind { Public, Private, FullPublic, FullPrivate, Unknown };

BlobKind blob_kind(std::u16string_view t) {
    if (equals(t, BCRYPT_ECCPUBLIC_BLOB_W) || equals(t, BCRYPT_PUBLIC_KEY_BLOB_W)) return BlobKind::Public;
    if (equals(t, BCRYPT_ECCPRIVATE_BLOB_W) || equals(t, BCRYPT_PRIVATE_KEY_BLOB_W)) return BlobKind::Private;
    if (equals(t, BCRYPT_ECCFULLPUBLIC_BLOB_W)) return BlobKind::FullPublic;
    if (equals(t, BCRYPT_ECCFULLPRIVATE_BLOB_W)) return BlobKind::FullPrivate;
    return BlobKind::Unknown;
}

u32 key_magic(const BcryptManager::EccKeyContext& k, bool priv) {
    const Curve& c = kCurves[k.curve];
    return k.ecdsa ? (priv ? c.ds_priv : c.ds_pub) : (priv ? c.dh_priv : c.dh_pub);
}

std::vector<u8> build_blob(const BcryptManager::EccKeyContext& k, BlobKind kind) {
    const Curve& c = kCurves[k.curve];
    const bool priv = kind == BlobKind::Private || kind == BlobKind::FullPrivate;
    std::vector<u8> out = le32(key_magic(k, priv));
    if (kind == BlobKind::Public || kind == BlobKind::Private) {
        append(out, le32(c.bytes));
    } else {
        // BCRYPT_ECCFULLKEY_BLOB: dwMagic then the ECC parameter header and
        // p,a,b,Gx,Gy,n,h (byte-identical to BCRYPT_ECC_PARAMETERS, probe).
        append(out, c.params, c.params_size);
    }
    append(out, k.x);
    append(out, k.y);
    if (priv) append(out, k.d);
    return out;
}

} // namespace

namespace ecc_host {

bool generate_ecdsa(u32 bits, Key& key) {
    for (const Curve& curve : kCurves) {
        if (curve.bits != bits) continue;
        if (!generate(curve, key.x, key.y, key.d)) return false;
        key.curve = static_cast<i32>(&curve - kCurves);
        key.ecdsa = key.finalized = key.has_private = true;
        return true;
    }
    return false;
}

bool load_ecdsa(u32 bits, std::span<const u8> blob, Key& key) {
    for (const Curve& curve : kCurves) {
        if (curve.bits != bits) continue;
        const usize size = curve.bytes;
        if (blob.size() != 8 + 3 * size ||
            rd32(blob.data()) != curve.ds_priv ||
            rd32(blob.data() + 4) != curve.bytes) return false;
        const auto x = blob.subspan(8, size);
        const auto y = blob.subspan(8 + size, size);
        const auto d = blob.subspan(8 + 2 * size, size);
        key.x.assign(x.begin(), x.end());
        key.y.assign(y.begin(), y.end());
        key.d.assign(d.begin(), d.end());
        if (!private_consistent(curve, key.x, key.y, key.d)) return false;
        key.curve = static_cast<i32>(&curve - kCurves);
        key.ecdsa = key.finalized = key.has_private = true;
        return true;
    }
    return false;
}

std::optional<std::vector<u8>> ecdsa_blob(const Key& key, std::u16string_view type) {
    const BlobKind kind = blob_kind(type);
    return kind == BlobKind::Unknown ? std::nullopt
                                     : std::optional(build_blob(key, kind));
}

std::optional<std::vector<u8>> sign(const Key& key, const std::vector<u8>& digest) {
    return ecdsa_sign(kCurves[key.curve], key.x, key.y, key.d, digest);
}

std::optional<bool> verify(const Key& key, const std::vector<u8>& digest,
                           const std::vector<u8>& signature) {
    const Curve& curve = kCurves[key.curve];
    if (signature.size() != 2 * curve.bytes) return false;
    return ecdsa_verify(curve, key.x, key.y, digest, signature);
}

} // namespace ecc_host

// =============================================================================
// Algorithm providers
// =============================================================================

u32 BcryptManager::import_ecc_public_point(bool ecdsa, i32 curve, std::span<const u8> x,
                                           std::span<const u8> y) {
    if (curve < 0 || curve > 2) return 0;
    const Curve& c = kCurves[curve];
    if (x.size() != c.bytes || y.size() != c.bytes) return 0;
    EccKeyContext k;
    k.ecdsa = ecdsa;
    k.curve = curve;
    k.curve_name = widen(c.name);
    k.alg_name = widen(ecdsa ? c.ecdsa_alg : c.ecdh_alg);
    static constexpr u32 kEcdh[3] = {BCRYPT_ECDH_P256_ALG_HANDLE, BCRYPT_ECDH_P384_ALG_HANDLE,
                                     BCRYPT_ECDH_P521_ALG_HANDLE};
    static constexpr u32 kEcdsa[3] = {BCRYPT_ECDSA_P256_ALG_HANDLE, BCRYPT_ECDSA_P384_ALG_HANDLE,
                                      BCRYPT_ECDSA_P521_ALG_HANDLE};
    k.provider = ecdsa ? kEcdsa[curve] : kEcdh[curve];
    k.finalized = true;
    k.x.assign(x.begin(), x.end());
    k.y.assign(y.begin(), y.end());
    if (!point_on_curve(c, k.x, k.y)) return 0;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const u32 handle = next_key_handle_++;
    ecc_keys_.emplace(handle, std::move(k));
    return handle;
}

std::optional<BcryptManager::AlgorithmContext> BcryptManager::ecc_pseudo_alg(u32 handle) {
    AlgorithmContext c{};
    c.alg = AlgType::ECDH;
    switch (handle) {
    case BCRYPT_ECDH_ALG_HANDLE: c.ecc_generic = true; return c;
    case BCRYPT_ECDH_P256_ALG_HANDLE: c.curve = 0; break;
    case BCRYPT_ECDH_P384_ALG_HANDLE: c.curve = 1; break;
    case BCRYPT_ECDH_P521_ALG_HANDLE: c.curve = 2; break;
    case BCRYPT_ECDSA_ALG_HANDLE: c.alg = AlgType::ECDSA; c.ecc_generic = true; return c;
    case BCRYPT_ECDSA_P256_ALG_HANDLE: c.alg = AlgType::ECDSA; c.curve = 0; break;
    case BCRYPT_ECDSA_P384_ALG_HANDLE: c.alg = AlgType::ECDSA; c.curve = 1; break;
    case BCRYPT_ECDSA_P521_ALG_HANDLE: c.alg = AlgType::ECDSA; c.curve = 2; break;
    default: return std::nullopt;
    }
    c.curve_name = widen(kCurves[c.curve].name);
    return c;
}

namespace {
bool is_ecc(const BcryptManager::AlgorithmContext& a) {
    return a.alg == BcryptManager::AlgType::ECDH || a.alg == BcryptManager::AlgType::ECDSA;
}

std::u16string provider_name(const BcryptManager::AlgorithmContext& a) {
    const bool dsa = a.alg == BcryptManager::AlgType::ECDSA;
    if (a.ecc_generic) return widen(dsa ? BCRYPT_ECDSA_ALGORITHM_W : BCRYPT_ECDH_ALGORITHM_W);
    return widen(dsa ? kCurves[a.curve].ecdsa_alg : kCurves[a.curve].ecdh_alg);
}
} // namespace

std::optional<u32> BcryptManager::ecc_open_algorithm_provider(Marshaler& m, GuestAddr ph_algorithm,
                                                              const std::u16string& name, u32 flags) {
    struct Entry { std::string_view name; AlgType alg; i32 curve; };
    const Entry entries[] = {
        {BCRYPT_ECDH_P256_ALGORITHM_W, AlgType::ECDH, 0},  {BCRYPT_ECDH_P384_ALGORITHM_W, AlgType::ECDH, 1},
        {BCRYPT_ECDH_P521_ALGORITHM_W, AlgType::ECDH, 2},  {BCRYPT_ECDH_ALGORITHM_W, AlgType::ECDH, -1},
        {BCRYPT_ECDSA_P256_ALGORITHM_W, AlgType::ECDSA, 0}, {BCRYPT_ECDSA_P384_ALGORITHM_W, AlgType::ECDSA, 1},
        {BCRYPT_ECDSA_P521_ALGORITHM_W, AlgType::ECDSA, 2}, {BCRYPT_ECDSA_ALGORITHM_W, AlgType::ECDSA, -1},
    };
    for (const Entry& e : entries) {
        if (!ascii_iequals(name, e.name)) continue;
        // Probe: HMAC flag -> STATUS_INVALID_PARAMETER for every ECC name; a
        // name that matches the registration only case-insensitively
        // ("ecdh_p256") reaches the primitive provider, which refuses it
        // with STATUS_NOT_SUPPORTED.
        if (flags & BCRYPT_ALG_HANDLE_HMAC_FLAG) return kInvalidParameter;
        if (!equals(name, e.name)) return kNotSupported;
        AlgorithmContext ctx{};
        ctx.alg = e.alg;
        ctx.curve = e.curve;
        ctx.ecc_generic = e.curve < 0;
        if (e.curve >= 0) ctx.curve_name = widen(kCurves[e.curve].name);
        const u32 handle = next_alg_handle_++;
        algorithm_contexts_.emplace(handle, ctx);
        if (m.write_ptr(ph_algorithm, handle).is_err()) {
            algorithm_contexts_.erase(handle);
            return kInvalidParameter;
        }
        return kSuccess;
    }
    return std::nullopt;
}

// =============================================================================
// Properties
// =============================================================================

std::optional<u32> BcryptManager::ecc_get_property(Marshaler& m, u32 h, GuestAddr psz_property,
                                                   GuestAddr pb_output, u32 cb_output,
                                                   GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto alg = lookup_alg(h);
    const bool alg_ecc = alg && is_ecc(*alg);
    auto key = ecc_keys_.find(h);
    auto secret = ecc_secrets_.find(h);
    if (!alg_ecc && key == ecc_keys_.end() && secret == ecc_secrets_.end()) return std::nullopt;

    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    if (!name_ok || flags != 0 || pcb_result == 0) return kInvalidParameter;

    const usize ptr_size = m.cpu_is_64bit() ? 8 : 4;
    std::vector<u8> value;
    bool pointer_value = false;  // ProviderHandle: written as a guest pointer
    u64 pointer = 0;
    auto put_u32 = [&](u32 v) { value = le32(v); };

    if (secret != ecc_secrets_.end()) {
        // Probe P256.secret.*: only ProviderHandle; the rest is
        // STATUS_INVALID_HANDLE with *pcbResult untouched.
        if (!equals(prop, BCRYPT_PROVIDER_HANDLE_W)) return kInvalidHandle;
        pointer_value = true;
        pointer = secret->second.provider;
    } else if (equals(prop, BCRYPT_PROVIDER_HANDLE_W)) {
        pointer_value = true;
        pointer = alg_ecc ? h : key->second.provider;
    } else if (alg_ecc) {
        const AlgorithmContext& a = *alg;
        const bool has_curve = a.curve >= 0;
        if (equals(prop, BCRYPT_KEY_LENGTHS_W)) {
            // Generic provider before a curve is chosen: 112..528 step 1.
            const u32 lo = has_curve ? kCurves[a.curve].bits : 112;
            const u32 hi = has_curve ? kCurves[a.curve].bits : 528;
            value = le32(lo);
            append(value, le32(hi));
            append(value, le32(has_curve ? 0 : 1));
        } else if (equals(prop, BCRYPT_ALGORITHM_NAME_W)) {
            value = u16_bytes(provider_name(a));
        } else if (equals(prop, BCRYPT_ECC_CURVE_NAME_W)) {
            if (a.curve_name.empty()) return kInvalidParameter;
            value = u16_bytes(a.curve_name);
        } else if (equals(prop, BCRYPT_ECC_PARAMETERS_W)) {
            if (!has_curve) return kInvalidParameter;
            value.assign(kCurves[a.curve].params, kCurves[a.curve].params + kCurves[a.curve].params_size);
        } else if (equals(prop, BCRYPT_ECC_CURVE_NAME_LIST_W)) {
            // BCRYPT_ECC_CURVE_NAMES { ULONG count; LPWSTR* names; } followed
            // by the pointer array and the strings, all inside pbOutput
            // (probe: 1434 bytes on x64, 1246 on x86).
            const usize header = ptr_size == 8 ? 16 : 8;
            const usize count = std::size(kBcryptEccCurveNameList);
            usize total = header + count * ptr_size;
            for (auto n : kBcryptEccCurveNameList) total += (n.size() + 1) * 2;
            if (m.memory().write_u32(pcb_result, static_cast<u32>(total)).is_err()) return kInvalidParameter;
            if (pb_output == 0) return kSuccess;
            if (cb_output < total) return kBufferTooSmall;
            std::vector<u8> out(total, 0);
            auto put_ptr = [&](usize at, u64 v) {
                for (usize i = 0; i < ptr_size; ++i) out[at + i] = static_cast<u8>(v >> (8 * i));
            };
            const usize array = header;
            out[0] = static_cast<u8>(count);
            put_ptr(ptr_size == 8 ? 8 : 4, pb_output + array);
            usize str = array + count * ptr_size;
            for (usize i = 0; i < count; ++i) {
                put_ptr(array + i * ptr_size, pb_output + str);
                const auto bytes = u16_bytes(widen(kBcryptEccCurveNameList[i]));
                std::memcpy(out.data() + str, bytes.data(), bytes.size());
                str += bytes.size();
            }
            return write_guest(m, pb_output, out) ? kSuccess : kInvalidParameter;
        } else {
            return kNotSupported;
        }
    } else {
        const EccKeyContext& k = key->second;
        const Curve& c = kCurves[k.curve];
        if (equals(prop, BCRYPT_ALGORITHM_NAME_W)) {
            value = u16_bytes(k.alg_name);
        } else if (equals(prop, BCRYPT_ECC_CURVE_NAME_W)) {
            if (k.curve_name.empty()) return kInvalidParameter;
            value = u16_bytes(k.curve_name);
        } else if (equals(prop, BCRYPT_KEY_LENGTH_W) || equals(prop, BCRYPT_KEY_STRENGTH_W) ||
                   equals(prop, BCRYPT_PUBLIC_KEY_LENGTH_W)) {
            put_u32(c.bits);
        } else if (equals(prop, BCRYPT_ECC_PARAMETERS_W)) {
            value.assign(c.params, c.params + c.params_size);
        } else if (equals(prop, BCRYPT_SIGNATURE_LENGTH_W)) {
            if (!k.ecdsa) {
                // Probe: an ECDH key answers the size query, then refuses
                // the read with STATUS_INVALID_HANDLE (*pcbResult = 4).
                if (m.memory().write_u32(pcb_result, 4).is_err()) return kInvalidParameter;
                return pb_output == 0 ? kSuccess : kInvalidHandle;
            }
            put_u32(2 * c.bytes);
        } else {
            return kNotSupported;
        }
    }

    if (pointer_value) {
        value.clear();
        for (usize i = 0; i < ptr_size; ++i) value.push_back(static_cast<u8>(pointer >> (8 * i)));
    }
    if (m.memory().write_u32(pcb_result, static_cast<u32>(value.size())).is_err()) return kInvalidParameter;
    if (pb_output == 0) return kSuccess;
    if (cb_output < value.size()) return kBufferTooSmall;
    return write_guest(m, pb_output, value) ? kSuccess : kInvalidParameter;
}

std::optional<u32> BcryptManager::ecc_set_property(Marshaler& m, u32 h, GuestAddr psz_property,
                                                   GuestAddr pb_input, u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (ecc_secrets_.contains(h)) return kInvalidHandle;  // probe P256.hkdf.* / secret.setkeylength
    auto alg = algorithm_contexts_.find(h);
    const bool alg_ecc = alg != algorithm_contexts_.end() && is_ecc(alg->second);
    const bool key = ecc_keys_.contains(h);
    if (!alg_ecc && !key) return std::nullopt;
    if (flags || !psz_property || !pb_input) return kInvalidParameter;
    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    if (!name_ok) return kInvalidParameter;
    // Keys and the named-curve providers have no writable ECC property.
    if (key || !alg->second.ecc_generic) return kNotSupported;
    AlgorithmContext& a = alg->second;
    if (equals(prop, BCRYPT_ECC_CURVE_NAME_W)) {
        if (a.curve >= 0) return kNotSupported;  // the curve is chosen once
        std::vector<u8> raw;
        if (!read_guest(m, pb_input, cb_input, raw)) return kInvalidParameter;
        auto name = bounded_name(raw);
        if (!name || name->empty()) return kInvalidParameter;
        bool known = false;
        for (auto n : kBcryptEccCurveNameList) known = known || ascii_iequals(*name, n);
        if (!known) return kInvalidParameter;
        const i32 curve = curve_from_name(*name);
        if (curve < 0) {
            report_unimplemented("BCryptSetProperty", "ECCCurveName curve other than NIST P-256/P-384/P-521");
            return kNotSupported;
        }
        a.curve = curve;
        a.curve_name = *name;  // reported back exactly as set (probe)
        return kSuccess;
    }
    if (equals(prop, BCRYPT_ECC_PARAMETERS_W)) {
        if (a.curve >= 0) return kNotSupported;
        std::vector<u8> raw;
        if (!read_guest(m, pb_input, cb_input, raw)) return kInvalidParameter;
        for (i32 i = 0; i < 3; ++i) {
            if (raw.size() == kCurves[i].params_size &&
                std::memcmp(raw.data(), kCurves[i].params, raw.size()) == 0) {
                a.curve = i;
                a.curve_name.clear();  // probe generic.setparams: no curve name
                return kSuccess;
            }
        }
        report_unimplemented("BCryptSetProperty", "ECCParameters other than NIST P-256/P-384/P-521");
        return kNotSupported;
    }
    return kNotSupported;
}

// =============================================================================
// Key pairs
// =============================================================================

u32 BcryptManager::bcrypt_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                            u32 length, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = dh_generate_key_pair(m, h_algorithm, ph_key, length, flags)) return *rc;
    if (auto rc = rsa_generate_key_pair(m, h_algorithm, ph_key, length, flags)) return *rc;
    const auto alg = lookup_alg(h_algorithm);
    if (!alg) return kInvalidHandle;
    if (!is_ecc(*alg)) {
        if (alg->alg == AlgType::AES || alg->alg == AlgType::RNG || digest_length(alg->alg) != 0)
            return kNotSupported;
        return kInvalidHandle;
    }
    if (flags != 0 || ph_key == 0) return kInvalidParameter;
    if (alg->curve < 0) return kInvalidParameter;  // generic, no curve yet
    const Curve& c = kCurves[alg->curve];
    if (length != 0 && length != c.bits) return kInvalidParameter;
    EccKeyContext k;
    k.ecdsa = alg->alg == AlgType::ECDSA;
    k.curve = alg->curve;
    k.curve_name = alg->curve_name;
    k.alg_name = provider_name(*alg);
    k.provider = h_algorithm;
    const u32 handle = next_key_handle_++;
    ecc_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        ecc_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

u32 BcryptManager::bcrypt_finalize_key_pair(u32 h_key, u32 flags) {
    // RSA generation releases the lock while it searches for primes.
    if (auto rc = rsa_finalize_key_pair(h_key, flags)) return *rc;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = dh_finalize_key_pair(h_key, flags)) return *rc;
    auto it = ecc_keys_.find(h_key);
    if (it == ecc_keys_.end()) return kInvalidHandle;
    if (flags != 0) return kInvalidParameter;
    EccKeyContext& k = it->second;
    if (k.finalized) return kInvalidHandle;  // probe final.again, pubonly.final
    if (!generate(kCurves[k.curve], k.x, k.y, k.d)) return kUnsuccessful;
    k.has_private = true;
    k.finalized = true;
    return kSuccess;
}

u32 BcryptManager::bcrypt_export_key(Marshaler& m, u32 h_key, u32 h_export_key,
                                     GuestAddr psz_blob_type, GuestAddr pb_output, u32 cb_output,
                                     GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = dh_export_key(m, h_key, h_export_key, psz_blob_type, pb_output, cb_output, pcb_result, flags))
        return *rc;
    if (auto rc = rsa_export_key(m, h_key, h_export_key, psz_blob_type, pb_output, cb_output, pcb_result, flags))
        return *rc;
    auto it = ecc_keys_.find(h_key);
    if (it == ecc_keys_.end()) {
        if (key_contexts_.contains(h_key)) {
            report_unimplemented("BCryptExportKey", "symmetric key blobs");
            return kNotSupported;
        }
        return kInvalidHandle;
    }
    const EccKeyContext& k = it->second;
    if (!k.finalized || h_export_key != 0) return kInvalidHandle;
    if (flags != 0 || psz_blob_type == 0 || pcb_result == 0) return kInvalidParameter;
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const BlobKind kind = blob_kind(type);
    if (kind == BlobKind::Unknown) return kNotSupported;
    const bool want_private = kind == BlobKind::Private || kind == BlobKind::FullPrivate;
    if (want_private && !k.has_private) {
        // Probe pubonly.export.priv / x.full.ecdsa.privfrompub: *pcbResult
        // gets the matching public blob size, then STATUS_INVALID_PARAMETER.
        const auto pub = build_blob(k, kind == BlobKind::Private ? BlobKind::Public : BlobKind::FullPublic);
        (void)m.memory().write_u32(pcb_result, static_cast<u32>(pub.size()));
        return kInvalidParameter;
    }
    const std::vector<u8> blob = build_blob(k, kind);
    if (m.memory().write_u32(pcb_result, static_cast<u32>(blob.size())).is_err()) return kInvalidParameter;
    if (pb_output == 0) return kSuccess;
    if (cb_output < blob.size()) return kBufferTooSmall;
    return write_guest(m, pb_output, blob) ? kSuccess : kInvalidParameter;
}

u32 BcryptManager::bcrypt_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                          GuestAddr psz_blob_type, GuestAddr ph_key,
                                          GuestAddr pb_input, u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = dh_import_key_pair(m, h_algorithm, h_import_key, psz_blob_type, ph_key, pb_input, cb_input, flags))
        return *rc;
    if (auto rc = rsa_import_key_pair(m, h_algorithm, h_import_key, psz_blob_type, ph_key, pb_input, cb_input, flags))
        return *rc;
    const auto alg = lookup_alg(h_algorithm);
    if (!alg) return kInvalidHandle;
    if (!is_ecc(*alg)) {
        report_unimplemented("BCryptImportKeyPair", "non-ECC algorithm providers");
        return kNotSupported;
    }
    if (h_import_key != 0) return kInvalidHandle;
    if (psz_blob_type == 0 || ph_key == 0 || pb_input == 0) return kInvalidParameter;
    if (flags & ~BCRYPT_NO_KEY_VALIDATION) return kInvalidParameter;
    const bool validate = (flags & BCRYPT_NO_KEY_VALIDATION) == 0;
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const BlobKind kind = blob_kind(type);
    if (kind == BlobKind::Unknown) return kNotSupported;
    const bool dsa = alg->alg == AlgType::ECDSA;
    const bool priv = kind == BlobKind::Private || kind == BlobKind::FullPrivate;

    std::vector<u8> in;
    if (!read_guest(m, pb_input, cb_input, in)) {
        (void)m.raise_access_violation(false, pb_input);
        return kAccessViolation;
    }
    // Magic: this provider's family, public/private as the blob type says;
    // a curve magic must match the provider curve, the generic magic needs
    // a known curve (probe imp.* and generic.*import*).
    auto magic_curve = [&](u32 magic, i32& curve, bool& generic_magic) -> bool {
        generic_magic = false;
        for (i32 i = 0; i < 3; ++i) {
            const Curve& c = kCurves[i];
            const u32 want = dsa ? (priv ? c.ds_priv : c.ds_pub) : (priv ? c.dh_priv : c.dh_pub);
            if (magic == want) {
                curve = i;
                return true;
            }
        }
        const u32 generic = dsa ? (priv ? BCRYPT_ECDSA_PRIVATE_GENERIC_MAGIC : BCRYPT_ECDSA_PUBLIC_GENERIC_MAGIC)
                                : (priv ? BCRYPT_ECDH_PRIVATE_GENERIC_MAGIC : BCRYPT_ECDH_PUBLIC_GENERIC_MAGIC);
        if (magic == generic) {
            generic_magic = true;
            curve = -1;
            return true;
        }
        return false;
    };

    EccKeyContext k;
    k.ecdsa = dsa;
    k.alg_name = provider_name(*alg);
    k.provider = h_algorithm;
    k.finalized = true;
    k.has_private = priv;
    i32 curve = -1;
    usize n = 0;
    const u8* body = nullptr;

    if (kind == BlobKind::Public || kind == BlobKind::Private) {
        if (in.size() < kEccKeyBlobHeader) return kInvalidParameter;
        bool generic_magic = false;
        if (!magic_curve(rd32(in.data()), curve, generic_magic)) return kInvalidParameter;
        if (generic_magic) curve = alg->curve;
        if (curve < 0) return kInvalidParameter;
        if (alg->curve >= 0 && curve != alg->curve) return kInvalidParameter;
        n = kCurves[curve].bytes;
        if (rd32(in.data() + 4) != n) return kInvalidParameter;
        if (in.size() < kEccKeyBlobHeader + (priv ? 3 : 2) * n) return kInvalidParameter;
        body = in.data() + kEccKeyBlobHeader;
        // Named magic into a curve-less generic provider names the key by
        // the canonical curve (probe generic.nocurve.import.curve).
        k.curve_name = alg->curve >= 0 ? alg->curve_name : widen(kCurves[curve].name);
    } else {
        // BCRYPT_ECCFULLKEY_BLOB. Sizes are summed in 64 bits; a total that
        // does not fit a ULONG is STATUS_INTEGER_OVERFLOW (probe: an
        // ordinary ECC blob passed as ECCFULL*BLOB).
        if (in.size() < kEccFullKeyBlobHeader) return kBufferTooSmall;
        const u64 field = rd32(in.data() + 16), order = rd32(in.data() + 20);
        const u64 cofactor = rd32(in.data() + 24), seed = rd32(in.data() + 28);
        const u64 need = kEccFullKeyBlobHeader + 5 * field + order + cofactor + seed + 2 * field +
                         (priv ? order : 0);
        if (need > 0xFFFFFFFFull) return kIntegerOverflow;
        if (in.size() < need) return kBufferTooSmall;
        if (rd32(in.data() + 4) != 1) return kNotSupported;  // dwVersion
        bool generic_magic = false;
        i32 magic_c = -1;
        if (!magic_curve(rd32(in.data()), magic_c, generic_magic)) return kInvalidParameter;
        if (rd32(in.data() + 8) != 1) return kInvalidParameter;  // ECC_PRIME_SHORT_WEIERSTRASS_CURVE
        // Domain parameters (dwCurveGenerationAlgId and the seed are not
        // part of the curve) must be one Vitreo implements.
        for (i32 i = 0; i < 3; ++i) {
            const Curve& c = kCurves[i];
            if (field != c.bytes || order != c.bytes || cofactor != 1) continue;
            const usize params = 5 * c.bytes;
            if (std::memcmp(in.data() + kEccFullKeyBlobHeader, c.params + 28, params) == 0 &&
                std::memcmp(in.data() + kEccFullKeyBlobHeader + params, c.params + 28 + params, c.bytes + 1) == 0)
                curve = i;
        }
        if (curve < 0) {
            if (alg->ecc_generic && alg->curve < 0) {
                report_unimplemented("BCryptImportKeyPair", "ECCFULL blob of a curve other than NIST P-256/P-384/P-521");
                return kNotSupported;
            }
            return kInvalidParameter;
        }
        if (!generic_magic && magic_c != curve) return kInvalidParameter;
        if (alg->curve >= 0 && curve != alg->curve) return kInvalidParameter;
        n = kCurves[curve].bytes;
        body = in.data() + kEccFullKeyBlobHeader + 6 * n + 1 + seed;
        k.curve_name = alg->curve >= 0 ? alg->curve_name
                                       : (alg->ecc_generic ? std::u16string() : widen(kCurves[curve].name));
    }
    const Curve& c = kCurves[curve];
    k.curve = curve;
    k.x.assign(body, body + n);
    k.y.assign(body + n, body + 2 * n);
    if (priv) k.d.assign(body + 2 * n, body + 3 * n);

    if (priv && !scalar_in_range(c, k.d)) return kInvalidParameter;
    if (priv && all_zero(k.x) && all_zero(k.y)) {
        // Probe imp.priv.zeroxy: Windows computes the public key from d.
        auto pub = derive_public(c, k.d);
        if (!pub) return kInvalidParameter;
        k.x = pub->first;
        k.y = pub->second;
    } else if (validate) {
        if (!point_on_curve(c, k.x, k.y)) return kInvalidParameter;
        if (priv && !private_consistent(c, k.x, k.y, k.d)) return kInvalidParameter;
    }
    const u32 handle = next_key_handle_++;
    ecc_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        ecc_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

u32 BcryptManager::bcrypt_import_key(u32 h_algorithm) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto alg = lookup_alg(h_algorithm);
    if (alg && (is_ecc(*alg) || alg->alg == AlgType::DH || alg->alg == AlgType::RSA))
        return kNotSupported;  // probe ecdh.importkey, alg.importkey (DH, RSA)
    report_unimplemented("BCryptImportKey", "symmetric key blobs");
    return 0xC0000002u;  // STATUS_NOT_IMPLEMENTED
}

// =============================================================================
// Secret agreement and key derivation
// =============================================================================

u32 BcryptManager::bcrypt_secret_agreement(Marshaler& m, u32 h_priv_key, u32 h_pub_key,
                                           GuestAddr ph_secret, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = dh_secret_agreement(m, h_priv_key, h_pub_key, ph_secret, flags)) return *rc;
    if (rsa_keys_.contains(h_priv_key) || rsa_keys_.contains(h_pub_key)) return kNotSupported;  // bcrypt_rsa_probe m.agree
    auto priv = ecc_keys_.find(h_priv_key);
    auto pub = ecc_keys_.find(h_pub_key);
    if (priv == ecc_keys_.end() || pub == ecc_keys_.end()) return kInvalidHandle;
    if (flags != 0 || ph_secret == 0) return kInvalidParameter;
    const EccKeyContext& a = priv->second;
    const EccKeyContext& b = pub->second;
    if (a.ecdsa) return kNotSupported;                   // probe ecdsa.*.agree
    if (b.ecdsa || a.curve != b.curve) return kInvalidParameter;  // agree.mixed
    if (!b.finalized) return kInvalidHandle;             // crash case 1
    if (!a.finalized || !a.has_private) {
        // Windows bcrypt.dll faults on a private-key argument that holds no
        // private key (unfinalized or public-only; crash cases 0, 6, 7).
        (void)m.raise_access_violation(false, 0);
        return kAccessViolation;
    }
    auto z = exchange(kCurves[a.curve], a.x, a.y, a.d, b.x, b.y);
    if (!z) {
        report_unimplemented("BCryptSecretAgreement", "key imported with BCRYPT_NO_KEY_VALIDATION that is not a curve point");
        return kNotSupported;
    }
    EccSecretContext s;
    s.kdf.z = std::move(*z);
    s.kdf.concat_digest = kConcatDigest[a.curve];
    s.curve = a.curve;
    s.provider = a.provider;
    const u32 handle = next_secret_handle_++;
    ecc_secrets_.emplace(handle, std::move(s));
    if (m.write_ptr(ph_secret, handle).is_err()) {
        ecc_secrets_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

u32 BcryptManager::bcrypt_destroy_secret(u32 h_secret) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (dh_secrets_.erase(h_secret) != 0) return kSuccess;
    return ecc_secrets_.erase(h_secret) != 0 ? kSuccess : kInvalidHandle;
}

u32 BcryptManager::bcrypt_derive_key(Marshaler& m, u32 h_secret, GuestAddr psz_kdf,
                                     GuestAddr p_parameter_list, GuestAddr pb_derived_key,
                                     u32 cb_derived_key, GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto dh = dh_secrets_.find(h_secret); dh != dh_secrets_.end())
        return bcrypt_kdf::derive_key(m, dh->second.kdf, psz_kdf, p_parameter_list, pb_derived_key,
                                      cb_derived_key, pcb_result, flags);
    auto it = ecc_secrets_.find(h_secret);
    if (it == ecc_secrets_.end()) return kInvalidHandle;
    return bcrypt_kdf::derive_key(m, it->second.kdf, psz_kdf, p_parameter_list, pb_derived_key, cb_derived_key,
                                  pcb_result, flags);
}

// =============================================================================
// ECDSA
// =============================================================================

u32 BcryptManager::bcrypt_sign_hash(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                    GuestAddr pb_input, u32 cb_input, GuestAddr pb_output,
                                    u32 cb_output, GuestAddr pcb_result, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = rsa_sign_hash(m, h_key, p_padding_info, pb_input, cb_input, pb_output, cb_output, pcb_result, flags))
        return *rc;
    auto it = ecc_keys_.find(h_key);
    if (it == ecc_keys_.end()) {
        if (key_contexts_.contains(h_key)) return kNotSupported;
        return kInvalidHandle;
    }
    const EccKeyContext& k = it->second;
    if (!k.ecdsa) return kNotSupported;  // probe sign.ecdhkey, crash case 5
    // Probe x.ecdsa.*.flag*: BCRYPT_PAD_PKCS1/BCRYPT_PAD_PSS are tolerated
    // with no padding info; any padding info or other flag is refused.
    if (pb_input == 0 || cb_input == 0 || p_padding_info != 0 ||
        (flags & ~(BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PSS)) != 0 || pcb_result == 0)
        return kInvalidParameter;
    if (!k.finalized || !k.has_private) return kInvalidParameter;  // sign.pubkey, gen.sign.prefinal
    const Curve& c = kCurves[k.curve];
    const u32 size = 2 * c.bytes;
    if (m.memory().write_u32(pcb_result, size).is_err()) return kInvalidParameter;
    if (pb_output == 0) return kSuccess;
    if (cb_output < size) return kBufferTooSmall;
    std::vector<u8> digest;
    if (!read_guest(m, pb_input, cb_input, digest)) {
        (void)m.raise_access_violation(false, pb_input);
        return kAccessViolation;
    }
    auto sig = ecdsa_sign(c, k.x, k.y, k.d, digest);
    if (!sig) {
        report_unimplemented("BCryptSignHash", "key imported with BCRYPT_NO_KEY_VALIDATION that is not a curve point");
        return kNotSupported;
    }
    return write_guest(m, pb_output, *sig) ? kSuccess : kInvalidParameter;
}

u32 BcryptManager::bcrypt_verify_signature(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                           GuestAddr pb_hash, u32 cb_hash, GuestAddr pb_signature,
                                           u32 cb_signature, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (auto rc = rsa_verify_signature(m, h_key, p_padding_info, pb_hash, cb_hash, pb_signature, cb_signature, flags))
        return *rc;
    auto it = ecc_keys_.find(h_key);
    if (it == ecc_keys_.end()) {
        if (key_contexts_.contains(h_key)) return kNotSupported;
        return kInvalidHandle;
    }
    const EccKeyContext& k = it->second;
    if (!k.ecdsa) return kNotSupported;
    if (pb_hash == 0 || cb_hash == 0 || pb_signature == 0 || p_padding_info != 0 ||
        (flags & ~(BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PSS)) != 0)
        return kInvalidParameter;
    if (!k.finalized) return kInvalidParameter;
    const Curve& c = kCurves[k.curve];
    if (cb_signature != 2 * c.bytes) return kInvalidParameter;  // verify.short/long
    std::vector<u8> digest, sig;
    if (!read_guest(m, pb_hash, cb_hash, digest) || !read_guest(m, pb_signature, cb_signature, sig)) {
        (void)m.raise_access_violation(false, pb_hash);
        return kAccessViolation;
    }
    auto ok = ecdsa_verify(c, k.x, k.y, digest, sig);
    if (!ok) {
        report_unimplemented("BCryptVerifySignature", "key imported with BCRYPT_NO_KEY_VALIDATION that is not a curve point");
        return kNotSupported;
    }
    return *ok ? kSuccess : kInvalidSignature;
}

// =============================================================================
// Thunks
// =============================================================================

namespace {
u32 handle_arg(u64 raw) { return raw > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(raw); }
u32 u32_arg(Marshaler& m, usize i) { return static_cast<u32>(m.arg(i)); }

void bcrypt_BCryptGenerateKeyPair(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_generate_key_pair(m, handle_arg(m.arg(0)), m.arg_ptr(1), u32_arg(m, 2), u32_arg(m, 3)));
}

void bcrypt_BCryptFinalizeKeyPair(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_finalize_key_pair(handle_arg(m.arg(0)), u32_arg(m, 1)));
}

void bcrypt_BCryptExportKey(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_export_key(m, handle_arg(m.arg(0)), handle_arg(m.arg(1)), m.arg_ptr(2),
                                       m.arg_ptr(3), u32_arg(m, 4), m.arg_ptr(5), u32_arg(m, 6)));
}

void bcrypt_BCryptImportKeyPair(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_import_key_pair(m, handle_arg(m.arg(0)), handle_arg(m.arg(1)), m.arg_ptr(2),
                                            m.arg_ptr(3), m.arg_ptr(4), u32_arg(m, 5), u32_arg(m, 6)));
}

void bcrypt_BCryptImportKey(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_import_key(handle_arg(m.arg(0))));
}

void bcrypt_BCryptSecretAgreement(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_secret_agreement(m, handle_arg(m.arg(0)), handle_arg(m.arg(1)), m.arg_ptr(2),
                                             u32_arg(m, 3)));
}

void bcrypt_BCryptDestroySecret(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_destroy_secret(handle_arg(m.arg(0))));
}

void bcrypt_BCryptDeriveKey(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_derive_key(m, handle_arg(m.arg(0)), m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3),
                                       u32_arg(m, 4), m.arg_ptr(5), u32_arg(m, 6)));
}

void bcrypt_BCryptSignHash(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_sign_hash(m, handle_arg(m.arg(0)), m.arg_ptr(1), m.arg_ptr(2), u32_arg(m, 3),
                                      m.arg_ptr(4), u32_arg(m, 5), m.arg_ptr(6), u32_arg(m, 7)));
}

void bcrypt_BCryptVerifySignature(Marshaler& m, BcryptManager& mgr) {
    m.set_return(mgr.bcrypt_verify_signature(m, handle_arg(m.arg(0)), m.arg_ptr(1), m.arg_ptr(2),
                                             u32_arg(m, 3), m.arg_ptr(4), u32_arg(m, 5), u32_arg(m, 6)));
}

// x86 stack bytes: each function's RET immediate in SysWOW64 bcrypt.dll.
constexpr ExportRow<BcryptManager> kBcryptEccExports[] = {
    row<BcryptManager, bcrypt_BCryptGenerateKeyPair>("BCryptGenerateKeyPair", 0, 16),
    row<BcryptManager, bcrypt_BCryptFinalizeKeyPair>("BCryptFinalizeKeyPair", 0, 8),
    row<BcryptManager, bcrypt_BCryptExportKey>("BCryptExportKey", 0, 28),
    row<BcryptManager, bcrypt_BCryptImportKeyPair>("BCryptImportKeyPair", 0, 28),
    row<BcryptManager, bcrypt_BCryptImportKey>("BCryptImportKey", 0, 36),
    row<BcryptManager, bcrypt_BCryptSecretAgreement>("BCryptSecretAgreement", 0, 16),
    row<BcryptManager, bcrypt_BCryptDestroySecret>("BCryptDestroySecret", 0, 4),
    row<BcryptManager, bcrypt_BCryptDeriveKey>("BCryptDeriveKey", 0, 28),
    row<BcryptManager, bcrypt_BCryptSignHash>("BCryptSignHash", 0, 32),
    row<BcryptManager, bcrypt_BCryptVerifySignature>("BCryptVerifySignature", 0, 28),
};
} // namespace

void add_bcrypt_ecc_exports(DllExports& exports, BcryptManager& mgr) {
    append_rows(exports, kBcryptEccExports, mgr);
}

} // namespace vitreo::winapi::bcrypt
