// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file crypto_internal.hpp
/// @brief State shared by the legacy advapi32 CryptoAPI exports.
///
/// Private to advapi32's security implementation; not a published surface.
/// The crypto_*_exports.cpp files each register one slice of the Crypt*
/// API and share this process-wide handle state (providers, hashes, keys)
/// through crypt_state(), plus the small helpers below. Moved out of the
/// function body they were local to when security_registration.cpp was split.

#include <vitreo/common.hpp>

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include <CommonCrypto/CommonDigest.h>

namespace vitreo::winapi::capi {

/// One provider of the legacy CryptoAPI catalogue (kCapiProviders in
/// crypto_provider_exports.cpp).
struct CapiProviderInfo {
    u32 type;
    const char* name;
    const char* enumalgs;     ///< PROV_ENUMALGS records, hex
    const char* enumalgs_ex;  ///< PROV_ENUMALGS_EX records, hex
};

struct HashCtx {
    u32 provider{0};
    u32 alg_id{0};
    std::variant<std::monostate,
                 CC_MD5_CTX, CC_SHA1_CTX, CC_SHA256_CTX, CC_SHA512_CTX,
                 CC_MD2_CTX, CC_MD4_CTX> ctx;
    std::vector<u8> finished_digest; // populated lazily on HP_HASHVAL
};
struct KeyCtx {
    u32 provider{0};
    u32 key_spec{0};
    u32 alg_id{0};
    u8 blob_type{0};
    u32 pubexp{0};
    bool exportable{false};
    std::vector<u8> modulus_be;  // big-endian modulus for RSA public keys
    std::vector<u8> prime1_be;
    std::vector<u8> prime2_be;
    std::vector<u8> exponent1_be;
    std::vector<u8> exponent2_be;
    std::vector<u8> coefficient_be;
    std::vector<u8> private_exponent_be;
    std::vector<u8> raw_key;     // PLAINTEXTKEYBLOB material (unused yet)
    /// Symmetric key parameters (CryptSetKeyParam / CryptGetKeyParam,
    /// crypto_symmetric.cpp); filled with the provider's defaults on first
    /// use (sym_ready).
    bool sym_ready{false};
    std::vector<u8> iv;            ///< KP_IV
    std::vector<u8> salt;          ///< KP_SALT / KP_SALT_EX
    u32 mode{0};                   ///< KP_MODE (CRYPT_MODE_*)
    u32 mode_bits{0};              ///< KP_MODE_BITS
    u32 padding{0};                ///< KP_PADDING
    u32 permissions{0x3F};         ///< KP_PERMISSIONS
    u32 effective_bits{0};         ///< KP_EFFECTIVE_KEYLEN (RC2, DES, 3DES)
    /// The running cipher between CryptEncrypt / CryptDecrypt calls with
    /// Final FALSE: the chaining register of a block mode, and RC4's state.
    bool stream_active{false};
    std::vector<u8> chain;
    std::vector<u8> pending;       ///< decrypt: the held-back last block
    u8 rc4_s[256]{};
    u8 rc4_i{0}, rc4_j{0};
};
struct ProviderCtx {
    u32 type{0};
    u32 flags{0};
    std::string container;
    std::map<u32, KeyCtx> user_keys;
    const CapiProviderInfo* info{nullptr};
    std::string name;          ///< PP_NAME: as the caller spelled it
    u32 refs{1};               ///< CryptContextAddRef count
    bool verify{false};        ///< CRYPT_VERIFYCONTEXT
    usize enum_alg{0};         ///< PP_ENUMALGS cursor
    usize enum_alg_ex{0};      ///< PP_ENUMALGS_EX cursor
    usize enum_container{0};   ///< PP_ENUMCONTAINERS cursor
};
struct CryptState {
    std::mutex mtx;
    /// Key containers that exist, per keyset (0 user, 1 machine).
    /// The user's default container exists, as on the measured box
    /// (probe acq_default_container). Containers live for the
    /// process: key persistence across processes is not modelled.
    std::set<std::string> containers[2];
    bool default_container_seeded{false};
    std::map<u32, HashCtx> hashes;
    std::map<u32, ProviderCtx> providers;
    std::map<u32, KeyCtx> keys;
    /// PP_CLIENT_HWND: the parent window for provider UI (the software
    /// providers here show none).
    u64 client_hwnd{0};
    u32 next_prov{0xCAFE0001u};
    u32 next_hash{0xBEEF0001u};
    u32 next_key{0xA11C0001u};
};

/// The process-wide CryptoAPI state (every Crypt* export reads and writes it).
[[nodiscard]] CryptState& crypt_state();

/// A WinTrust verification-only RSA/AES provider, released with its state.
[[nodiscard]] u32 acquire_verify_rsa_aes_provider();
bool release_provider(u32 handle);

/// CryptoAPI symmetric ciphers (crypto_symmetric.cpp): RC2 (RFC 2268, with
/// the effective key length), RC4, DES and 3DES in CBC, ECB and 8-bit CFB,
/// PKCS#5 padding, the key's salt appended to its key material, and the
/// chaining state carried across non-final calls.
[[nodiscard]] bool capi_symmetric_alg(u32 alg_id) noexcept;
/// Fill a symmetric key's KP_* defaults on first use.
void capi_key_defaults(KeyCtx& key);
/// CryptEncrypt / CryptDecrypt of @p data in place for a symmetric key;
/// 0 or the error (NTE_BAD_DATA, NTE_BAD_LEN, ERROR_INTERNAL_ERROR).
[[nodiscard]] u32 capi_symmetric_crypt(KeyCtx& key, bool encrypt, bool final, std::vector<u8>& data);
/// Restart the running cipher (KP_IV / KP_SALT / KP_EFFECTIVE_KEYLEN
/// changes and the end of a Final call).
void capi_symmetric_reset(KeyCtx& key);

/// Decode a lowercase hex string; a trailing odd nibble is ignored.
[[nodiscard]] std::vector<u8> capi_hex(std::string_view hex);

/// Whether `alg` is one of the provider's PP_ENUMALGS algorithms.
[[nodiscard]] bool capi_alg_known(const CapiProviderInfo& p, u32 alg);

/// HP_HASHSIZE of every hash the catalogue offers.
[[nodiscard]] u32 capi_digest_length(u32 alg);

/// Finish into finished_digest; false when there is nothing to
/// finish (an SSL3_SHAMD5 hash whose value was never set).
[[nodiscard]] bool capi_hash_finish(HashCtx& hc);

} // namespace vitreo::winapi::capi
