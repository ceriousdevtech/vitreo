// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_dh.cpp
/// @brief bcrypt.dll Diffie-Hellman provider (BCRYPT_DH_ALGORITHM, L"DH"):
/// the algorithm provider and its pseudo-handle, BCryptGenerateKeyPair,
/// BCRYPT_DH_PARAMETERS, BCryptFinalizeKeyPair, DH key blobs (and the legacy
/// CAPIDH*BLOB forms), BCryptImportKeyPair validation, BCryptSecretAgreement,
/// properties, and BCryptDeriveKey through the shared KDFs (bcrypt_kdf.cpp),
/// including HKDF.
///
/// Contract: Microsoft Learn (BCRYPT_DH_KEY_BLOB, BCRYPT_DH_PARAMETER_HEADER,
/// CNG Property Identifiers, BCryptGenerateKeyPair, BCryptFinalizeKeyPair,
/// BCryptSecretAgreement, BCryptDeriveKey, "Diffie-Hellman Version 3
/// Public/Private Key BLOBs"), Windows SDK bcrypt.h / wincrypt.h /
/// winerror.h / ntstatus.h (dh_contract.inc, ecc_contract.inc, generated),
/// and every undocumented status, size, ordering, group and byte measured by
/// tools/oracle_probe/bcrypt_dh_probe.c on Windows 11 x64 and x86
/// (bcrypt_dh_probe{,.x86,.crash}.expected). Notable measured rules:
///  * key sizes: KeyLengths 512..4096 step 8; 0 selects 1024;
///  * groups when no DHParameters were set: 2048..4095 bits use RFC 7919
///    ffdhe2048, 3072..4095 ffdhe3072, 4096 ffdhe4096 (zero-extended to the
///    key size); smaller sizes generate a FIPS 186-style group (160-bit
///    subgroup up to 1024 bits, 256-bit above); private exponents are below
///    the subgroup order, 256 bits for ffdhe2048/3072 and RFC 3526
///    modp_2048/3072, 384 bits for ffdhe4096/modp_4096, and uniform below p
///    for any other parameters;
///  * DHParameters/import check only the modulus (>= 32 bits, odd) and the
///    public value (y mod p not 0, 1 or p-1 unless BCRYPT_NO_KEY_VALIDATION;
///    y == 0 always refused, recomputed from x in private blobs);
///  * agreement of keys with different (p, g) succeeds with an all-zero secret;
///  * DHParameters set after finalization succeeds and leaves the key
///    faulting on every use (raised here as the same access violation).

#include "bcrypt.hpp"
#include "bcrypt_bignum.hpp"
#include "bcrypt_common.hpp"
#include "bcrypt_digest.hpp"
#include "winapi/core/marshaler.hpp"

#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline bcrypt {

namespace {
#include "ecc_contract.inc"
#include "dh_contract.inc"

using namespace bcrypt_common;
using bcrypt_bignum::BigNum;
using bcrypt_bignum::Montgomery;

constexpr u32 kSuccess = ECC_STATUS_SUCCESS;
constexpr u32 kAccessViolation = ECC_STATUS_ACCESS_VIOLATION;
constexpr u32 kInvalidHandle = ECC_STATUS_INVALID_HANDLE;
constexpr u32 kInvalidParameter = ECC_STATUS_INVALID_PARAMETER;
constexpr u32 kBufferTooSmall = ECC_STATUS_BUFFER_TOO_SMALL;
constexpr u32 kNotSupported = ECC_STATUS_NOT_SUPPORTED;
constexpr u32 kInvalidBufferSize = DH_STATUS_INVALID_BUFFER_SIZE;

// Measured (bcrypt_dh_probe alg.KeyLengths, gen.*, def.0, ie.pub.cb*, ie.pbits*).
constexpr u32 kKeyLengthsMin = 512, kKeyLengthsMax = 4096, kKeyLengthsStep = 8;
constexpr u32 kLegacyBitLengthStep = 64;  // CAPIDHPRIVATEBLOB bitlenP (legacy.size*)
constexpr u32 kDefaultKeyBits = 1024;
constexpr usize kMinModulusBits = 32;

constexpr usize kDhKeyBlobHeader = 8;           // BCRYPT_DH_KEY_BLOB
constexpr usize kDhParameterHeader = 12;        // BCRYPT_DH_PARAMETER_HEADER
constexpr usize kLegacyPrivHeader = 8 + 20 + 24; // BLOBHEADER + DHPRIVKEY_VER3
constexpr u8 kLegacyBlobVersion = 3;             // Learn: version 3 blobs
constexpr u32 kDssSeedUnavailable = 0xFFFFFFFFu; // Learn DSSSEED: counter 0xFFFFFFFF = no seed

struct StandardGroup {
    const u8* prime;
    usize bytes;
    usize exponent_bits;  // measured private-exponent size (bcrypt_dh_probe / x lengths)
};

const StandardGroup kStandardGroups[] = {
    {kDhFfdhe2048Prime, sizeof(kDhFfdhe2048Prime), 256}, {kDhFfdhe3072Prime, sizeof(kDhFfdhe3072Prime), 256},
    {kDhFfdhe4096Prime, sizeof(kDhFfdhe4096Prime), 384}, {kDhModp2048Prime, sizeof(kDhModp2048Prime), 256},
    {kDhModp3072Prime, sizeof(kDhModp3072Prime), 256},   {kDhModp4096Prime, sizeof(kDhModp4096Prime), 384},
};

/// A recognised standard group (generator 2, numerically equal prime).
const StandardGroup* standard_group(const BigNum& p, const BigNum& g) {
    if (compare(g, BigNum::from_u64(2)) != 0) return nullptr;
    for (const auto& s : kStandardGroups)
        if (compare(p, BigNum::from_be(s.prime, s.bytes)) == 0) return &s;
    return nullptr;
}

bool is_dh(const std::optional<BcryptManager::AlgorithmContext>& a) {
    return a && a->alg == BcryptManager::AlgType::DH;
}

/// Modulus checks shared by DHParameters and import.
u32 check_modulus(const BigNum& p) {
    if (p.bit_length() < kMinModulusBits) return kInvalidBufferSize;
    if (!p.is_odd()) return kInvalidParameter;
    return kSuccess;
}

/// y mod p in {0, 1, p-1} (BCryptImportKeyPair public-value validation).
bool degenerate_public(const BigNum& y, const BigNum& p) {
    const BigNum r = mod(y, p);
    return r.is_zero() || compare(r, BigNum::from_u64(1)) == 0 || compare(r, sub_u64(p, 1)) == 0;
}

std::vector<u8> reversed(const u8* p, usize n) { return std::vector<u8>(std::reverse_iterator<const u8*>(p + n),
                                                                        std::reverse_iterator<const u8*>(p)); }

enum class Blob { Public, Private, LegacyPublic, LegacyPrivate, Unknown };

Blob blob_kind(std::u16string_view t) {
    if (equals(t, BCRYPT_DH_PUBLIC_BLOB_W) || equals(t, BCRYPT_PUBLIC_KEY_BLOB_W)) return Blob::Public;
    if (equals(t, BCRYPT_DH_PRIVATE_BLOB_W) || equals(t, BCRYPT_PRIVATE_KEY_BLOB_W)) return Blob::Private;
    if (equals(t, LEGACY_DH_PUBLIC_BLOB_W)) return Blob::LegacyPublic;
    if (equals(t, LEGACY_DH_PRIVATE_BLOB_W)) return Blob::LegacyPrivate;
    return Blob::Unknown;
}

std::vector<u8> build_blob(const BcryptManager::DhKeyContext& k, Blob kind) {
    const u32 n = k.bytes;
    std::vector<u8> out;
    if (kind == Blob::Public || kind == Blob::Private) {
        out = le32(kind == Blob::Private ? BCRYPT_DH_PRIVATE_MAGIC : BCRYPT_DH_PUBLIC_MAGIC);
        append(out, le32(n));
        append(out, k.p);
        append(out, k.g);
        append(out, k.y);
        if (kind == Blob::Private) append(out, k.x);
        return out;
    }
    // BLOBHEADER, DHPUBKEY_VER3 / DHPRIVKEY_VER3 (no q or j: bitlenQ = bitlenJ
    // = 0, DSSSEED unavailable), then p, g, y [, x] little-endian
    // (bcrypt_dh_probe G512.legacy.*).
    const bool priv = kind == Blob::LegacyPrivate;
    out = {static_cast<u8>(priv ? PRIVATEKEYBLOB : PUBLICKEYBLOB), kLegacyBlobVersion, 0, 0};
    append(out, le32(CALG_DH_SF));
    append(out, le32(priv ? kDhPrivKeyVer3Magic : kDhPubKeyVer3Magic));
    append(out, le32(n * 8));  // bitlenP
    append(out, le32(0));      // bitlenQ
    append(out, le32(0));      // bitlenJ
    if (priv) append(out, le32(n * 8));  // bitlenX
    append(out, le32(kDssSeedUnavailable));
    out.resize(out.size() + 20, 0);  // DSSSEED.seed
    append(out, reversed(k.p.data(), n));
    append(out, reversed(k.g.data(), n));
    append(out, reversed(k.y.data(), n));
    if (priv) append(out, reversed(k.x.data(), n));
    return out;
}

std::vector<u8> parameters_blob(const BcryptManager::DhKeyContext& k) {
    std::vector<u8> out = le32(static_cast<u32>(kDhParameterHeader + 2 * k.bytes));
    append(out, le32(BCRYPT_DH_PARAMETERS_MAGIC));
    append(out, le32(k.bytes));
    append(out, k.p);
    append(out, k.g);
    return out;
}

/// Private exponent and public value for p, g already in `k`.
void make_key_pair(BcryptManager::DhKeyContext& k, const BigNum* subgroup_order) {
    const BigNum p = BigNum::from_be(k.p), g = BigNum::from_be(k.g);
    BigNum x;
    if (subgroup_order) {
        x = bcrypt_bignum::random_range(BigNum::from_u64(1), sub_u64(*subgroup_order, 1));
    } else if (const StandardGroup* s = standard_group(p, g)) {
        BigNum hi;
        hi.limbs.assign(s->exponent_bits / 64, ~u64(0));
        x = bcrypt_bignum::random_range(BigNum::from_u64(1), hi);
    } else {
        x = bcrypt_bignum::random_range(BigNum::from_u64(1), sub_u64(p, 1));
    }
    const Montgomery mont(p);
    k.x = x.to_be(k.bytes);
    k.y = mont.pow(g, x, 8 * usize(k.bytes)).to_be(k.bytes);
}

} // namespace

// =============================================================================
// Algorithm provider
// =============================================================================

std::optional<u32> BcryptManager::dh_open_algorithm_provider(Marshaler& m, GuestAddr ph_algorithm,
                                                             const std::u16string& name, u32 flags) {
    if (!ascii_iequals(name, BCRYPT_DH_ALGORITHM_W)) return std::nullopt;
    // Probe open.lower / open.hmac / open.flag1: a case-only match and any
    // flag are STATUS_INVALID_PARAMETER.
    if (!equals(name, BCRYPT_DH_ALGORITHM_W) || flags != 0) return kInvalidParameter;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    AlgorithmContext ctx{};
    ctx.alg = AlgType::DH;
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

std::optional<u32> BcryptManager::dh_get_property(Marshaler& m, u32 h, GuestAddr psz_property,
                                                  GuestAddr pb_output, u32 cb_output, GuestAddr pcb_result,
                                                  u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const bool alg = is_dh(lookup_alg(h));
    auto key = dh_keys_.find(h);
    auto secret = dh_secrets_.find(h);
    if (!alg && key == dh_keys_.end() && secret == dh_secrets_.end()) return std::nullopt;
    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    if (!name_ok || flags != 0 || pcb_result == 0) return kInvalidParameter;

    std::vector<u8> value;
    auto pointer = [&](u64 v) {
        const usize size = m.cpu_is_64bit() ? 8 : 4;
        for (usize i = 0; i < size; ++i) value.push_back(static_cast<u8>(v >> (8 * i)));
    };
    if (equals(prop, BCRYPT_PROVIDER_HANDLE_W)) {
        pointer(alg ? h : key != dh_keys_.end() ? key->second.provider : secret->second.provider);
    } else if (equals(prop, BCRYPT_ALGORITHM_NAME_W)) {
        value = u16_bytes(widen(BCRYPT_DH_ALGORITHM_W));
    } else if (secret != dh_secrets_.end()) {
        return kInvalidParameter;  // probe G512.secret.KeyLength / DHParameters
    } else if (alg) {
        if (!equals(prop, BCRYPT_KEY_LENGTHS_W)) return kNotSupported;
        value = le32(kKeyLengthsMin);  // BCRYPT_KEY_LENGTHS_STRUCT
        append(value, le32(kKeyLengthsMax));
        append(value, le32(kKeyLengthsStep));
    } else {
        const DhKeyContext& k = key->second;
        if (equals(prop, BCRYPT_KEY_LENGTH_W) || equals(prop, BCRYPT_KEY_STRENGTH_W) ||
            equals(prop, BCRYPT_PUBLIC_KEY_LENGTH_W)) {
            value = le32(k.bytes * 8);
        } else if (equals(prop, BCRYPT_DH_PARAMETERS_W)) {
            if (!k.has_params) {
                // Probe pre.DHParameters: the size query answers, the read
                // is STATUS_INVALID_HANDLE.
                const u32 size = static_cast<u32>(kDhParameterHeader + 2 * k.bytes);
                if (m.memory().write_u32(pcb_result, size).is_err()) return kInvalidParameter;
                return pb_output == 0 ? kSuccess : kInvalidHandle;
            }
            value = parameters_blob(k);
        } else {
            return kNotSupported;
        }
    }
    return put_property(m, value, pb_output, cb_output, pcb_result, kInvalidParameter, kBufferTooSmall);
}

std::optional<u32> BcryptManager::dh_set_property(Marshaler& m, u32 h, GuestAddr psz_property, GuestAddr pb_input,
                                                  u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto alg = algorithm_contexts_.find(h);
    const bool is_alg = alg != algorithm_contexts_.end() && alg->second.alg == AlgType::DH;
    auto key = dh_keys_.find(h);
    auto secret = dh_secrets_.find(h);
    if (!is_alg && key == dh_keys_.end() && secret == dh_secrets_.end()) return std::nullopt;
    bool name_ok = false;
    const std::u16string prop = read_name(m, psz_property, name_ok);
    if (!name_ok) return kInvalidParameter;
    if (secret != dh_secrets_.end()) {
        if (auto rc = bcrypt_kdf::hkdf_set_property(m, secret->second.kdf, prop, pb_input, cb_input, flags))
            return *rc;
        return kInvalidParameter;  // probe G512.secret.setkeylength
    }
    if (is_alg) {
        if (flags || !pb_input) return kInvalidParameter;
        return kNotSupported;  // probe alg.set.params / alg.set.keylength
    }
    DhKeyContext& k = key->second;
    if (!equals(prop, BCRYPT_DH_PARAMETERS_W)) return kInvalidParameter;  // probe pre.set.keylength
    // Probe setp.*: the header's cbLength is not checked; cbInput must hold
    // header + p + g of the key's size (longer is accepted).
    if (flags != 0 || pb_input == 0 || cb_input == 0) return kInvalidParameter;
    const usize need = kDhParameterHeader + 2 * usize(k.bytes);
    if (cb_input < need) return kBufferTooSmall;
    std::vector<u8> in;
    if (!read_guest(m, pb_input, need, in)) return kInvalidParameter;
    if (rd32(in.data() + 4) != BCRYPT_DH_PARAMETERS_MAGIC) return kInvalidParameter;
    if (rd32(in.data() + 8) != k.bytes) return kInvalidParameter;
    const BigNum p = BigNum::from_be(in.data() + kDhParameterHeader, k.bytes);
    if (const u32 st = check_modulus(p); st != kSuccess) return st;
    const BigNum g = BigNum::from_be(in.data() + kDhParameterHeader + k.bytes, k.bytes);
    k.p.assign(in.begin() + kDhParameterHeader, in.begin() + kDhParameterHeader + k.bytes);
    k.g = mod(g, p).to_be(k.bytes);  // probe setp.gbig / setp.gp: stored reduced
    k.has_params = true;
    // Probe crash13-17: accepted on a finalized or imported key too, which
    // then faults on export and agreement.
    if (k.finalized) k.poisoned = true;
    return kSuccess;
}

// =============================================================================
// Key pairs
// =============================================================================

std::optional<u32> BcryptManager::dh_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                                       u32 length, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!is_dh(lookup_alg(h_algorithm))) return std::nullopt;
    if (flags != 0 || ph_key == 0) return kInvalidParameter;
    const u32 bits = length == 0 ? kDefaultKeyBits : length;
    if (bits % kKeyLengthsStep != 0 || bits < kKeyLengthsMin || bits > kKeyLengthsMax) return kInvalidParameter;
    DhKeyContext k;
    k.provider = h_algorithm;
    k.bytes = bits / 8;
    const u32 handle = next_key_handle_++;
    dh_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        dh_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

std::optional<u32> BcryptManager::dh_finalize_key_pair(u32 h_key, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = dh_keys_.find(h_key);
    if (it == dh_keys_.end()) return std::nullopt;
    if (flags != 0) return kInvalidParameter;
    DhKeyContext& k = it->second;
    if (k.finalized) return kInvalidHandle;  // probe set.final.again, crash12
    std::optional<BigNum> order;
    if (!k.has_params) {
        const usize bits = usize(k.bytes) * 8;
        if (bits >= 2048) {
            const StandardGroup& s = bits >= 4096 ? kStandardGroups[2] : bits >= 3072 ? kStandardGroups[1]
                                                                                       : kStandardGroups[0];
            k.p = BigNum::from_be(s.prime, s.bytes).to_be(k.bytes);
            k.g = BigNum::from_u64(2).to_be(k.bytes);
        } else {
            auto group = bcrypt_bignum::generate_dsa_group(bits, bits <= 1024 ? 160 : 256);
            k.p = group.p.to_be(k.bytes);
            k.g = group.g.to_be(k.bytes);
            order = group.q;
        }
        k.has_params = true;
    }
    make_key_pair(k, order ? &*order : nullptr);
    k.has_private = true;
    k.finalized = true;
    return kSuccess;
}

std::optional<u32> BcryptManager::dh_export_key(Marshaler& m, u32 h_key, u32 h_export_key, GuestAddr psz_blob_type,
                                                GuestAddr pb_output, u32 cb_output, GuestAddr pcb_result,
                                                u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto it = dh_keys_.find(h_key);
    if (it == dh_keys_.end()) return std::nullopt;
    const DhKeyContext& k = it->second;
    if (!k.finalized || h_export_key != 0) return kInvalidHandle;  // probe pre.export.pub, crash2
    if (k.poisoned) {
        (void)m.raise_access_violation(false, 0);  // probe crash13/14
        return kAccessViolation;
    }
    if (flags != 0 || psz_blob_type == 0 || pcb_result == 0) return kInvalidParameter;
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const Blob kind = blob_kind(type);
    if (kind == Blob::Unknown) return kNotSupported;  // probe final.foo / final.eccpub
    const bool priv = kind == Blob::Private || kind == Blob::LegacyPrivate;
    if (priv && !k.has_private) return kInvalidParameter;  // probe pubB.export.priv (no *pcbResult)
    const bool legacy = kind == Blob::LegacyPublic || kind == Blob::LegacyPrivate;
    return put_property(m, build_blob(k, kind), pb_output, cb_output, pcb_result, kInvalidParameter,
                        legacy ? NTE_BUFFER_TOO_SMALL : kBufferTooSmall);
}

std::optional<u32> BcryptManager::dh_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                                     GuestAddr psz_blob_type, GuestAddr ph_key, GuestAddr pb_input,
                                                     u32 cb_input, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!is_dh(lookup_alg(h_algorithm))) return std::nullopt;
    if (h_import_key != 0) return kInvalidHandle;  // probe crash10
    if (psz_blob_type == 0 || ph_key == 0 || pb_input == 0) return kInvalidParameter;
    if (flags & ~BCRYPT_NO_KEY_VALIDATION) return kInvalidParameter;
    const bool validate = (flags & BCRYPT_NO_KEY_VALIDATION) == 0;
    bool ok = false;
    const std::u16string type = read_name(m, psz_blob_type, ok);
    if (!ok) return kInvalidParameter;
    const Blob kind = blob_kind(type);
    // Probe ie.pub.legacy / G512.legacy.imp.pub*: CAPIDHPUBLICBLOB import is
    // refused, as is every other blob type.
    if (kind == Blob::Unknown || kind == Blob::LegacyPublic) return kInvalidParameter;
    std::vector<u8> in;
    if (!read_guest(m, pb_input, cb_input, in)) {
        (void)m.raise_access_violation(false, pb_input);
        return kAccessViolation;
    }
    const bool priv = kind != Blob::Public;
    DhKeyContext k;
    k.provider = h_algorithm;
    if (kind == Blob::Public || kind == Blob::Private) {
        if (in.size() < kDhKeyBlobHeader) return kInvalidParameter;
        if (rd32(in.data()) != (priv ? BCRYPT_DH_PRIVATE_MAGIC : BCRYPT_DH_PUBLIC_MAGIC)) return kInvalidParameter;
        const u32 n = rd32(in.data() + 4);
        if (n < kKeyLengthsMin / 8 || n > kKeyLengthsMax / 8) return kInvalidParameter;
        if (in.size() != kDhKeyBlobHeader + (priv ? 4 : 3) * usize(n)) return kInvalidParameter;
        k.bytes = n;
        const u8* body = in.data() + kDhKeyBlobHeader;
        k.p.assign(body, body + n);
        k.g.assign(body + n, body + 2 * n);
        k.y.assign(body + 2 * n, body + 3 * n);
        if (priv) k.x.assign(body + 3 * n, body + 4 * n);
    } else {
        // CAPIDHPRIVATEBLOB (G512.legacy.imp.priv.*).
        if (in.size() < kLegacyPrivHeader) return NTE_BAD_DATA;
        const u32 alg_id = rd32(in.data() + 4);
        if (in[0] != PRIVATEKEYBLOB || in[1] != kLegacyBlobVersion || in[2] != 0 || in[3] != 0 ||
            (alg_id != CALG_DH_SF && alg_id != CALG_DH_EPHEM) || rd32(in.data() + 8) != kDhPrivKeyVer3Magic)
            return NTE_BAD_DATA;
        const u32 bitlen_p = rd32(in.data() + 12), bitlen_q = rd32(in.data() + 16);
        const u32 bitlen_j = rd32(in.data() + 20), bitlen_x = rd32(in.data() + 24);
        if (bitlen_p % kLegacyBitLengthStep != 0 || bitlen_p < kKeyLengthsMin || bitlen_p > kKeyLengthsMax ||
            bitlen_x > bitlen_p)
            return NTE_NOT_SUPPORTED;
        if (bitlen_q != 0 || bitlen_j != 0) {
            report_unimplemented("BCryptImportKeyPair", "CAPIDHPRIVATEBLOB with q or j (bitlenQ/bitlenJ != 0)");
            return kNotSupported;
        }
        const u32 n = bitlen_p / 8;
        if (in.size() < kLegacyPrivHeader + 4 * usize(n)) return NTE_BAD_DATA;
        k.bytes = n;
        const u8* body = in.data() + kLegacyPrivHeader;
        k.p = reversed(body, n);
        k.g = reversed(body + n, n);
        k.y = reversed(body + 2 * n, n);
        // Only the low ceil(bitlenX / 8) bytes of x are taken (legacy.imp.priv.bitlenx*).
        std::vector<u8> x_le(body + 3 * n, body + 4 * n);
        std::fill(x_le.begin() + (bitlen_x + 7) / 8, x_le.end(), 0);
        k.x = reversed(x_le.data(), n);
    }
    const BigNum p = BigNum::from_be(k.p);
    if (const u32 st = check_modulus(p); st != kSuccess) return st;
    BigNum y = BigNum::from_be(k.y);
    if (priv) {
        const BigNum x = BigNum::from_be(k.x);
        if (x.is_zero()) return kInvalidParameter;  // ie.x0
        if (y.is_zero()) {
            // ie.priv.y0: the public value is computed from x.
            const Montgomery mont(p);
            k.y = mont.pow(BigNum::from_be(k.g), x, 8 * usize(k.bytes)).to_be(k.bytes);
            y = BigNum::from_be(k.y);
        } else if (validate && degenerate_public(y, p)) {
            return kInvalidParameter;  // ie.priv.y1
        }
    } else {
        if (y.is_zero()) return kInvalidParameter;                         // ie.y0(.novalidate)
        if (validate && degenerate_public(y, p)) return kInvalidParameter;  // ie.y1 / ie.ypm1 / ie.yp
    }
    k.finalized = true;
    k.has_params = true;
    k.has_private = priv;
    const u32 handle = next_key_handle_++;
    dh_keys_.emplace(handle, std::move(k));
    if (m.write_ptr(ph_key, handle).is_err()) {
        dh_keys_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

// =============================================================================
// Secret agreement
// =============================================================================

std::optional<u32> BcryptManager::dh_secret_agreement(Marshaler& m, u32 h_priv_key, u32 h_pub_key,
                                                      GuestAddr ph_secret, u32 flags) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto priv = dh_keys_.find(h_priv_key);
    auto pub = dh_keys_.find(h_pub_key);
    const bool a_dh = priv != dh_keys_.end(), b_dh = pub != dh_keys_.end();
    if (!a_dh && !b_dh) return std::nullopt;
    if (!a_dh || !b_dh) {
        // Probe mix.agree.dh_ecdh / ecdh_dh: a DH key with an ECC key.
        const u32 other = a_dh ? h_pub_key : h_priv_key;
        return ecc_keys_.contains(other) ? kInvalidParameter : kInvalidHandle;
    }
    if (flags != 0 || ph_secret == 0) return kInvalidParameter;  // agree.flag, crash9
    const DhKeyContext& a = priv->second;
    const DhKeyContext& b = pub->second;
    if (!a.finalized || a.poisoned || b.poisoned) {
        // Windows bcrypt.dll faults on an unfinalized private key (crash0)
        // and on a key given DHParameters after finalization (crash15).
        (void)m.raise_access_violation(false, 0);
        return kAccessViolation;
    }
    if (!b.finalized || !a.has_private || a.bytes != b.bytes) return kInvalidParameter;  // crash1/3/4, 512x1024
    std::vector<u8> z(a.bytes, 0);
    // Probe mix.agree.diffg / diffp / privg2: different (p, g) agree to an
    // all-zero secret.
    if (a.p == b.p && a.g == b.g) {
        const Montgomery mont(BigNum::from_be(a.p));
        z = mont.pow(BigNum::from_be(b.y), BigNum::from_be(a.x), 8 * usize(a.bytes)).to_be(a.bytes);
    }
    DhSecretContext s;
    s.kdf.z = std::move(z);
    // SP800_56A_CONCAT on DH secrets is SHA-256 at every size (probe
    // *.ab.concat.size = 32, concat.* bytes).
    s.kdf.concat_digest = bcrypt_digest::DigestId::SHA256;
    s.provider = a.provider;
    const u32 handle = next_secret_handle_++;
    dh_secrets_.emplace(handle, std::move(s));
    if (m.write_ptr(ph_secret, handle).is_err()) {
        dh_secrets_.erase(handle);
        return kInvalidParameter;
    }
    return kSuccess;
}

} // namespace vitreo::winapi::bcrypt
