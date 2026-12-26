// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_kdf.cpp
/// @brief BCryptDeriveKey KDFs on agreed secrets (see header).
///
/// Contract: Microsoft Learn BCryptDeriveKey and BCryptSetProperty (HKDF
/// secret properties), Windows SDK bcrypt.h (ecc_contract.inc / dh_contract.inc,
/// generated), and every status, size and byte measured by
/// tools/oracle_probe/bcrypt_ecdh_probe.c and bcrypt_dh_probe.c on Windows 11
/// x64 and x86.

#include "bcrypt_kdf.hpp"
#include "bcrypt_common.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::bcrypt_kdf {

namespace {
#include "ecc_contract.inc"
#include "dh_contract.inc"

using namespace bcrypt_common;
using bcrypt_digest::DigestId;

constexpr u32 kSuccess = ECC_STATUS_SUCCESS;
constexpr u32 kUnsuccessful = ECC_STATUS_UNSUCCESSFUL;
constexpr u32 kAccessViolation = ECC_STATUS_ACCESS_VIOLATION;
constexpr u32 kInvalidParameter = ECC_STATUS_INVALID_PARAMETER;
constexpr u32 kNotSupported = ECC_STATUS_NOT_SUPPORTED;

struct KdfBuffer {
    u32 type;
    std::vector<u8> data;
};

/// Reads a BCryptBufferDesc. Windows reads the caller's buffers directly, so
/// an unreadable descriptor or buffer faults (probe: a NULL pvBuffer with a
/// non-zero cbBuffer kills the process); that is raised as the same access
/// violation. Returns kSuccess or kAccessViolation.
u32 read_kdf_buffers(Marshaler& m, GuestAddr desc, std::vector<KdfBuffer>& out) {
    out.clear();
    if (desc == 0) return kSuccess;
    const bool x64 = m.cpu_is_64bit();
    const usize ptr = x64 ? 8 : 4;
    std::vector<u8> head;
    if (!read_guest(m, desc, 8 + ptr, head)) {
        (void)m.raise_access_violation(false, desc);
        return kAccessViolation;
    }
    const u32 count = rd32(head.data() + 4);
    const GuestAddr list = x64 ? (u64(rd32(head.data() + 8)) | (u64(rd32(head.data() + 12)) << 32))
                               : rd32(head.data() + 8);
    const usize entry = 8 + ptr;
    for (u32 i = 0; i < count; ++i) {
        std::vector<u8> e;
        const GuestAddr at = list + i * entry;
        if (!read_guest(m, at, entry, e)) {
            (void)m.raise_access_violation(false, at);
            return kAccessViolation;
        }
        KdfBuffer b;
        const u32 cb = rd32(e.data());
        b.type = rd32(e.data() + 4);
        const GuestAddr pv = x64 ? (u64(rd32(e.data() + 8)) | (u64(rd32(e.data() + 12)) << 32))
                                 : rd32(e.data() + 8);
        if (cb != 0 && !read_guest(m, pv, cb, b.data)) {
            (void)m.raise_access_violation(false, pv);
            return kAccessViolation;
        }
        out.push_back(std::move(b));
    }
    return kSuccess;
}

const KdfBuffer* first_of(const std::vector<KdfBuffer>& list, u32 type) {
    for (const auto& b : list)
        if (b.type == type) return &b;
    return nullptr;
}

/// KDF_HASH_ALGORITHM: absent -> `fallback`; must be NUL-terminated within
/// cbBuffer (else STATUS_INVALID_PARAMETER); exact CNG hash identifier, else
/// STATUS_NOT_SUPPORTED, except a registered non-hash algorithm of the hash
/// interface (AES-CMAC/AES-GMAC) which is STATUS_INVALID_PARAMETER.
u32 kdf_hash(const std::vector<KdfBuffer>& list, DigestId fallback, DigestId& out) {
    const KdfBuffer* b = first_of(list, KDF_HASH_ALGORITHM);
    if (!b) {
        out = fallback;
        return kSuccess;
    }
    auto name = bounded_name(b->data);
    if (!name) return kInvalidParameter;
    if (auto id = bcrypt_digest::digest_from_cng_name(*name)) {
        out = *id;
        return kSuccess;
    }
    if (equals(*name, BCRYPT_AES_CMAC_ALGORITHM_W) || equals(*name, BCRYPT_AES_GMAC_ALGORITHM_W))
        return kInvalidParameter;
    return kNotSupported;
}

std::vector<u8> tls_p_hash(DigestId id, const std::vector<u8>& secret, const std::vector<u8>& seed,
                           usize size) {
    std::vector<u8> out, a = seed;
    while (out.size() < size) {
        a = bcrypt_digest::hmac(id, secret, a);
        std::vector<u8> in = a;
        append(in, seed);
        append(out, bcrypt_digest::hmac(id, secret, in));
    }
    out.resize(size);
    return out;
}

/// RFC 5869 HKDF-Expand.
std::vector<u8> hkdf_expand(DigestId id, const std::vector<u8>& prk, const std::vector<u8>& info, usize size) {
    std::vector<u8> out, t;
    for (u32 counter = 1; out.size() < size; ++counter) {
        bcrypt_digest::Hmac h(id, prk.data(), prk.size());
        h.update(t);
        h.update(info);
        const u8 c = static_cast<u8>(counter);
        h.update(&c, 1);
        t = h.finish();
        append(out, t);
    }
    out.resize(size);
    return out;
}

} // namespace

u32 derive_key(Marshaler& m, Secret& s, GuestAddr psz_kdf, GuestAddr p_parameter_list, GuestAddr pb_derived_key,
               u32 cb_derived_key, GuestAddr pcb_result, u32 flags) {
    if (psz_kdf == 0 || pcb_result == 0) return kInvalidParameter;
    if (flags & ~KDF_USE_SECRET_AS_HMAC_KEY_FLAG) return kInvalidParameter;
    bool ok = false;
    const std::u16string kdf = read_name(m, psz_kdf, ok);
    if (!ok) return kInvalidParameter;
    enum class Kdf { Hash, Hmac, Tls, Concat, Raw, Hkdf } which;
    if (equals(kdf, BCRYPT_KDF_HASH_W)) which = Kdf::Hash;
    else if (equals(kdf, BCRYPT_KDF_HMAC_W)) which = Kdf::Hmac;
    else if (equals(kdf, BCRYPT_KDF_TLS_PRF_W)) which = Kdf::Tls;
    else if (equals(kdf, BCRYPT_KDF_SP80056A_CONCAT_W)) which = Kdf::Concat;
    else if (equals(kdf, BCRYPT_KDF_RAW_SECRET_W)) which = Kdf::Raw;
    else if (equals(kdf, BCRYPT_KDF_HKDF_W)) which = Kdf::Hkdf;
    else return kNotSupported;  // also case mismatches ("hash"; probe)
    if (s.consumed) return kInvalidParameter;
    // HKDF expands a secret finalized through BCryptSetProperty
    // (HkdfSaltAndFinalize / HkdfPrkAndFinalize). Windows refuses those
    // properties on ECDH secrets (STATUS_INVALID_HANDLE), so every ECDH HKDF
    // derivation is STATUS_INVALID_PARAMETER (probe P256.hkdf.*); DH secrets
    // take them (bcrypt_dh_probe G512.hkdf.*).
    if (which == Kdf::Hkdf && !s.hkdf_finalized) return kInvalidParameter;

    std::vector<KdfBuffer> params;
    if (const u32 st = read_kdf_buffers(m, p_parameter_list, params); st != kSuccess) return st;
    const bool size_query = pb_derived_key == 0 || cb_derived_key == 0;
    std::vector<u8> derived;
    usize copy_from_end = 0;  // RAW: a short buffer receives the tail

    switch (which) {
    case Kdf::Hash:
    case Kdf::Hmac: {
        DigestId id;
        if (const u32 st = kdf_hash(params, DigestId::SHA1, id); st != kSuccess) return st;
        std::vector<u8> prepend, append_bytes;
        for (const auto& b : params) {
            if (b.type == KDF_SECRET_PREPEND) append(prepend, b.data);
            else if (b.type == KDF_SECRET_APPEND) append(append_bytes, b.data);
        }
        if (which == Kdf::Hash) {
            if (size_query) {
                derived.resize(bcrypt_digest::digest_size(id));
                break;
            }
            bcrypt_digest::Digest d(id);
            d.update(prepend);
            d.update(s.z);
            d.update(append_bytes);
            derived = d.finish();
        } else {
            // Probe P256.hmac.size: the size query succeeds before the key
            // is required.
            if (size_query) {
                derived.resize(bcrypt_digest::digest_size(id));
                break;
            }
            const KdfBuffer* key = first_of(params, KDF_HMAC_KEY);
            const bool secret_key = (flags & KDF_USE_SECRET_AS_HMAC_KEY_FLAG) != 0;
            if (secret_key == (key != nullptr)) return kInvalidParameter;  // exactly one key source
            const std::vector<u8>& k = secret_key ? s.z : key->data;
            bcrypt_digest::Hmac h(id, k.data(), k.size());
            h.update(prepend);
            h.update(s.z);
            h.update(append_bytes);
            derived = h.finish();
        }
        break;
    }
    case Kdf::Tls: {
        const KdfBuffer* label = first_of(params, KDF_TLS_PRF_LABEL);
        const KdfBuffer* seed = first_of(params, KDF_TLS_PRF_SEED);
        const KdfBuffer* proto = first_of(params, KDF_TLS_PRF_PROTOCOL);
        if (!label || !seed) return kInvalidParameter;
        if (proto && proto->data.size() != 4) return kInvalidParameter;
        const u32 version = proto ? rd32(proto->data.data()) : 0;
        // Probe x.tls.proto.*: below TLS 1.2 (0x303) and DTLS 1.0 (0xfeff)
        // use the TLS 1.0 PRF; every other value the TLS 1.2 PRF.
        const bool tls12 = version >= 0x303 && version != 0xfeff;
        DigestId id = DigestId::SHA256;
        if (tls12) {
            if (const u32 st = kdf_hash(params, DigestId::SHA256, id); st != kSuccess) return st;
        }
        constexpr usize kTlsKeySize = 48;  // Learn: always 48 bytes
        if (size_query) {
            derived.resize(kTlsKeySize);
            break;
        }
        if (cb_derived_key != kTlsKeySize) return kInvalidParameter;
        std::vector<u8> ls = label->data;
        append(ls, seed->data);
        if (tls12) {
            derived = tls_p_hash(id, s.z, ls, kTlsKeySize);
        } else {
            const usize half = (s.z.size() + 1) / 2;
            const std::vector<u8> s1(s.z.data(), s.z.data() + half);
            const std::vector<u8> s2(s.z.data() + (s.z.size() - half), s.z.data() + s.z.size());
            derived = tls_p_hash(DigestId::MD5, s1, ls, kTlsKeySize);
            const auto sha = tls_p_hash(DigestId::SHA1, s2, ls, kTlsKeySize);
            for (usize i = 0; i < kTlsKeySize; ++i) derived[i] ^= sha[i];
        }
        break;
    }
    case Kdf::Concat: {
        const KdfBuffer* algid = first_of(params, KDF_ALGORITHMID);
        const KdfBuffer* u = first_of(params, KDF_PARTYUINFO);
        const KdfBuffer* v = first_of(params, KDF_PARTYVINFO);
        if (!algid || !u || !v) return kInvalidParameter;
        const DigestId id = s.concat_digest;
        if (size_query) {
            derived.resize(bcrypt_digest::digest_size(id));
            break;
        }
        std::vector<u8> other = algid->data;
        append(other, u->data);
        append(other, v->data);
        if (const KdfBuffer* b = first_of(params, KDF_SUPPPUBINFO)) append(other, b->data);
        if (const KdfBuffer* b = first_of(params, KDF_SUPPPRIVINFO)) append(other, b->data);
        for (u32 counter = 1; derived.size() < cb_derived_key; ++counter) {
            bcrypt_digest::Digest d(id);
            const u8 be[4] = {u8(counter >> 24), u8(counter >> 16), u8(counter >> 8), u8(counter)};
            d.update(be, 4);
            d.update(s.z);
            d.update(other);
            append(derived, d.finish());
        }
        derived.resize(cb_derived_key);
        s.consumed = true;  // probe x.consume.concat.then
        break;
    }
    case Kdf::Raw:
        // Learn: "the little-endian representation of the raw secret".
        derived.assign(s.z.rbegin(), s.z.rend());
        copy_from_end = 1;
        break;
    case Kdf::Hkdf: {
        // bcrypt_dh_probe G512.hkdf.*: the output size is the caller's; a
        // size query reports 0; the first KDF_HKDF_INFO is the info, other
        // buffer types are ignored; more than 255 blocks is
        // STATUS_UNSUCCESSFUL.
        if (size_query) {
            return m.memory().write_u32(pcb_result, 0).is_ok() ? kSuccess : kInvalidParameter;
        }
        const DigestId id = *s.hkdf_hash;
        if (cb_derived_key > 255 * bcrypt_digest::digest_size(id)) return kUnsuccessful;
        const KdfBuffer* info = first_of(params, KDF_HKDF_INFO);
        derived = hkdf_expand(id, s.hkdf_prk, info ? info->data : std::vector<u8>{}, cb_derived_key);
        break;
    }
    }

    if (size_query) {
        return m.memory().write_u32(pcb_result, static_cast<u32>(derived.size())).is_ok() ? kSuccess
                                                                                          : kInvalidParameter;
    }
    const usize n = std::min<usize>(cb_derived_key, derived.size());
    const u8* first = derived.data() + (copy_from_end ? derived.size() - n : 0);
    std::vector<u8> out(first, first + n);
    if (!write_guest(m, pb_derived_key, out)) {
        (void)m.raise_access_violation(true, pb_derived_key);
        return kAccessViolation;
    }
    (void)m.memory().write_u32(pcb_result, static_cast<u32>(n));
    return kSuccess;
}

std::optional<u32> hkdf_set_property(Marshaler& m, Secret& s, std::u16string_view prop, GuestAddr pb_input,
                                     u32 cb_input, u32 flags) {
    const bool hash = equals(prop, BCRYPT_HKDF_HASH_ALGORITHM_W);
    const bool salt = equals(prop, BCRYPT_HKDF_SALT_AND_FINALIZE_W);
    const bool prk = equals(prop, BCRYPT_HKDF_PRK_AND_FINALIZE_W);
    if (!hash && !salt && !prk) return std::nullopt;
    if (flags != 0) return kInvalidParameter;
    // Probe G512.hkdf.*: nothing changes once finalized.
    if (s.hkdf_finalized) return kInvalidParameter;
    std::vector<u8> in;
    if (cb_input != 0 && (pb_input == 0 || !read_guest(m, pb_input, cb_input, in))) return kInvalidParameter;
    if (hash) {
        auto name = bounded_name(in);
        if (!name) return kInvalidParameter;
        auto id = bcrypt_digest::digest_from_cng_name(*name);
        if (!id) return kNotSupported;  // probe hkdf.hash.foo / hkdf.hash.aes
        s.hkdf_hash = *id;              // replaceable until finalized (hkdf.hash.again)
        return kSuccess;
    }
    if (!s.hkdf_hash) return kInvalidParameter;  // hkdf.salt.nohash
    if (salt) {
        // RFC 5869 Extract: PRK = HMAC-Hash(salt, IKM); an empty salt is the
        // HMAC key of zero length (equal to HashLen zero bytes).
        s.hkdf_prk = bcrypt_digest::hmac(*s.hkdf_hash, in, s.z);
    } else {
        if (!in.empty()) return kInvalidParameter;  // hkdf.prk.input
        s.hkdf_prk = s.z;                           // the secret already is the PRK
    }
    s.hkdf_finalized = true;
    return kSuccess;
}

} // namespace vitreo::winapi::bcrypt_kdf
