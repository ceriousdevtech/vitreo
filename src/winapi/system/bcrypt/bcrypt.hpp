// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file bcrypt.hpp
/// @brief bcrypt.dll API stubs

#include <vitreo/common.hpp>
#include "winapi/core/thunk_registry.hpp"
#include "bcrypt_kdf.hpp"

#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <array>
#include <unordered_map>
#include <optional>
#include <mutex>
#include <string>
#include <variant>
#include <memory>
#include <span>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::inline bcrypt {

// =============================================================================
// BcryptManager
// =============================================================================

class BcryptManager {
public:
    enum class AlgType : u32 {
        SHA256 = 0,
        SHA1 = 1,
        MD5 = 2,
        AES = 3,
        RNG = 4,
        ECDH = 5,   // ECDH_P256/P384/P521 and generic ECDH (bcrypt_ecc.cpp)
        ECDSA = 6,  // ECDSA_P256/P384/P521 and generic ECDSA (bcrypt_ecc.cpp)
        DH = 7,     // Diffie-Hellman (bcrypt_dh.cpp)
        RSA = 8,    // RSA and RSA_SIGN (bcrypt_rsa.cpp)
    };

    static constexpr u32 kAlgHandleBase  = 0x1000;
    static constexpr u32 kHashHandleBase = 0x2000;
    static constexpr u32 kKeyHandleBase  = 0x3000;
    static constexpr u32 kSecretHandleBase = 0x40000000;

    enum class ChainingMode { Cbc, Ecb, Cfb };

    struct AlgorithmContext {
        AlgType alg;
        bool is_hmac = false;
        ChainingMode chaining_mode = ChainingMode::Cbc;
        // ECDH/ECDSA providers. curve: 0/1/2 = P-256/P-384/P-521, -1 unset
        // (generic provider before BCRYPT_ECC_CURVE_NAME/PARAMETERS is set).
        i32 curve = -1;
        bool ecc_generic = false;
        std::u16string curve_name;  // reported ECCCurveName; empty = none
        bool rsa_sign = false;      // RSA_SIGN provider (signatures only)
    };

    /// BCRYPT_KEY_HANDLE of an RSA key (bcrypt_rsa.cpp). Numbers are
    /// big-endian without leading zero bytes; n.size() is the block length.
    /// d, dp, dq, qinv are derived from e, p, q (Windows ignores the ones a
    /// blob carries; bcrypt_rsa_probe64.expected ie.full.bad*).
    struct RsaKeyContext {
        u32 provider = 0;           // BCRYPT_PROVIDER_HANDLE value
        bool sign_only = false;     // created by an RSA_SIGN provider
        bool finalized = false;     // BCryptGenerateKeyPair keys until finalize
        bool has_private = false;
        u32 bits = 0;               // KeyLength / BCRYPT_RSAKEY_BLOB BitLength
        std::vector<u8> e, n, p, q, d, dp, dq, qinv;
        std::shared_ptr<const void> host_private;  // cached SecKeyRef (CFRelease)
    };

    /// BCRYPT_KEY_HANDLE of an ECDH/ECDSA key pair or public key.
    struct EccKeyContext {
        bool ecdsa = false;
        i32 curve = 0;
        std::u16string curve_name;  // empty: no name (explicit parameters)
        std::u16string alg_name;    // provider BCRYPT_ALGORITHM_NAME
        u32 provider = 0;           // BCRYPT_PROVIDER_HANDLE value
        bool finalized = false;     // BCryptGenerateKeyPair keys until finalize
        bool has_private = false;
        std::vector<u8> x, y, d;    // big-endian, curve field size each
    };

    /// BCRYPT_SECRET_HANDLE from BCryptSecretAgreement.
    struct EccSecretContext {
        bcrypt_kdf::Secret kdf;     // z = shared x-coordinate, big-endian
        i32 curve = 0;
        u32 provider = 0;
    };

    /// BCRYPT_KEY_HANDLE of a DH key (bcrypt_dh.cpp). p, g, y, x are
    /// big-endian, `bytes` (cbKey) each.
    struct DhKeyContext {
        u32 provider = 0;
        u32 bytes = 0;
        bool finalized = false;    // imported keys are finalized
        bool has_params = false;   // p and g known (set, imported or finalized)
        bool has_private = false;
        bool poisoned = false;     // DHParameters set after finalize: Windows faults on use
        std::vector<u8> p, g, y, x;
    };

    /// BCRYPT_SECRET_HANDLE of a DH agreement.
    struct DhSecretContext {
        bcrypt_kdf::Secret kdf;
        u32 provider = 0;
    };

    struct HashContext {
        AlgType alg;
        bool is_hmac = false;
        bool reusable = false;   // BCRYPT_HASH_REUSABLE_FLAG: FinishHash restarts
        bool finished = false;   // non-reusable after FinishHash: handle unusable
        std::vector<u8> secret;  // HMAC key, kept to restart a reusable object
        std::variant<CC_SHA256_CTX, CC_SHA1_CTX, CC_MD5_CTX, CCHmacContext> ctx;
    };

    struct KeyContext {
        std::vector<u8> key_data;
        ChainingMode chaining_mode = ChainingMode::Cbc;
        u32 block_size = 16; // AES block size
        // Key-held feedback register (BCRYPT_INITIALIZATION_VECTOR): used when
        // pbIV is NULL and left at the final chaining value by every
        // successful CBC/CFB call (bcrypt_cipher_probe.expected).
        std::array<u8, 16> iv{};
        u32 message_block = 1;  // CFB BCRYPT_MESSAGE_BLOCK_LENGTH: 1 or 16
    };

    BcryptManager() = default;
    ~BcryptManager() = default;

    BcryptManager(const BcryptManager&) = delete;
    BcryptManager& operator=(const BcryptManager&) = delete;

    [[nodiscard]] u32 bcrypt_gen_random(Marshaler& m, u32 algorithm,
                                        GuestAddr buffer, u32 count, u32 flags);

    [[nodiscard]] u32 bcrypt_open_algorithm_provider(Marshaler& m,
                                                      GuestAddr ph_algorithm,
                                                      GuestAddr psz_alg_id,
                                                      GuestAddr psz_impl,
                                                      u32 flags);

    [[nodiscard]] u32 bcrypt_close_algorithm_provider(u32 h_algorithm, u32 flags);

    [[nodiscard]] u32 bcrypt_get_property(Marshaler& m, u32 h_object,
                                           GuestAddr psz_property,
                                           GuestAddr pb_output, u32 cb_output,
                                           GuestAddr pcb_result, u32 flags);

    [[nodiscard]] u32 bcrypt_set_property(Marshaler& m, u32 h_object,
                                           GuestAddr psz_property,
                                           GuestAddr pb_input, u32 cb_input,
                                           u32 flags);

    [[nodiscard]] u32 bcrypt_hash(Marshaler& m, u64 h_algorithm,
                                 GuestAddr pb_secret, u32 cb_secret,
                                 GuestAddr pb_input, u32 cb_input,
                                 GuestAddr pb_output, u32 cb_output);

    [[nodiscard]] u32 bcrypt_create_hash(Marshaler& m, u32 h_algorithm,
                                          GuestAddr ph_hash,
                                          GuestAddr pb_hash_object,
                                          u32 cb_hash_object,
                                          GuestAddr pb_secret, u32 cb_secret,
                                          u32 flags);

    [[nodiscard]] u32 bcrypt_hash_data(Marshaler& m, u32 h_hash,
                                        GuestAddr pb_input, u32 cb_input,
                                        u32 flags);

    [[nodiscard]] u32 bcrypt_finish_hash(Marshaler& m, u32 h_hash,
                                          GuestAddr pb_output, u32 cb_output,
                                          u32 flags);

    [[nodiscard]] u32 bcrypt_destroy_hash(u32 h_hash);

    [[nodiscard]] u32 bcrypt_duplicate_hash(Marshaler& m, u32 h_hash, GuestAddr ph_new_hash,
                                            GuestAddr pb_hash_object, u32 cb_hash_object,
                                            u32 flags);

    // AES symmetric key operations
    [[nodiscard]] u32 bcrypt_generate_symmetric_key(Marshaler& m, u32 h_algorithm,
                                                     GuestAddr ph_key,
                                                     GuestAddr pb_key_object,
                                                     u32 cb_key_object,
                                                     GuestAddr pb_secret,
                                                     u32 cb_secret, u32 flags);

    [[nodiscard]] u32 bcrypt_encrypt(Marshaler& m, u32 h_key,
                                      GuestAddr pb_input, u32 cb_input,
                                      GuestAddr pb_padding_info,
                                      GuestAddr pb_iv, u32 cb_iv,
                                      GuestAddr pb_output, u32 cb_output,
                                      GuestAddr pcb_result, u32 flags);

    [[nodiscard]] u32 bcrypt_decrypt(Marshaler& m, u32 h_key,
                                      GuestAddr pb_input, u32 cb_input,
                                      GuestAddr pb_padding_info,
                                      GuestAddr pb_iv, u32 cb_iv,
                                      GuestAddr pb_output, u32 cb_output,
                                      GuestAddr pcb_result, u32 flags);

    [[nodiscard]] u32 bcrypt_destroy_key(u32 h_key);

    // ECC (bcrypt_ecc.cpp): ECDH/ECDSA key pairs, blobs, secret agreement,
    // BCryptDeriveKey KDFs, ECDSA signatures.
    [[nodiscard]] u32 bcrypt_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                               u32 length, u32 flags);
    [[nodiscard]] u32 bcrypt_finalize_key_pair(u32 h_key, u32 flags);
    [[nodiscard]] u32 bcrypt_export_key(Marshaler& m, u32 h_key, u32 h_export_key,
                                        GuestAddr psz_blob_type, GuestAddr pb_output,
                                        u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] u32 bcrypt_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                             GuestAddr psz_blob_type, GuestAddr ph_key,
                                             GuestAddr pb_input, u32 cb_input, u32 flags);
    [[nodiscard]] u32 bcrypt_secret_agreement(Marshaler& m, u32 h_priv_key, u32 h_pub_key,
                                              GuestAddr ph_secret, u32 flags);
    [[nodiscard]] u32 bcrypt_destroy_secret(u32 h_secret);
    [[nodiscard]] u32 bcrypt_derive_key(Marshaler& m, u32 h_secret, GuestAddr psz_kdf,
                                        GuestAddr p_parameter_list, GuestAddr pb_derived_key,
                                        u32 cb_derived_key, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] u32 bcrypt_sign_hash(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                       GuestAddr pb_input, u32 cb_input, GuestAddr pb_output,
                                       u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] u32 bcrypt_verify_signature(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                              GuestAddr pb_hash, u32 cb_hash,
                                              GuestAddr pb_signature, u32 cb_signature,
                                              u32 flags);
    /// A finalized public ECDSA / ECDH key on NIST P-256 (curve 0), P-384 (1)
    /// or P-521 (2) from its big-endian coordinates, as
    /// crypt32!CryptImportPublicKeyInfoEx2 hands one out; its provider is
    /// the curve's pseudo-handle. 0 when the point is not on the curve.
    [[nodiscard]] u32 import_ecc_public_point(bool ecdsa, i32 curve, std::span<const u8> x,
                                              std::span<const u8> y);
    /// A finalized public RSA key (RSA provider, BCRYPT_RSA_ALG_HANDLE) from
    /// a big-endian modulus and exponent, as crypt32!CryptImportPublicKeyInfoEx2
    /// hands one out. 0 when BCryptImportKeyPair(BCRYPT_RSAPUBLIC_BLOB) would
    /// refuse the values; `status` receives its NTSTATUS.
    [[nodiscard]] u32 import_rsa_public_key(std::span<const u8> modulus, std::span<const u8> exponent,
                                            u32* status = nullptr);
    /// ECC algorithm pseudo-handles (BCRYPT_ECDH*_ALG_HANDLE, BCRYPT_ECDSA*).
    [[nodiscard]] static std::optional<AlgorithmContext> ecc_pseudo_alg(u32 handle);

    /// BCryptImportKey: symmetric blobs only; ECC providers refuse it.
    [[nodiscard]] u32 bcrypt_import_key(u32 h_algorithm);

    /// ECC algorithm-name check for BCryptOpenAlgorithmProvider. Returns
    /// nullopt when `name` is not an ECC algorithm (any case).
    [[nodiscard]] std::optional<u32> ecc_open_algorithm_provider(Marshaler& m,
                                                                 GuestAddr ph_algorithm,
                                                                 const std::u16string& name,
                                                                 u32 flags);
    /// BCryptGetProperty/SetProperty for ECC providers, keys and secrets;
    /// nullopt when the handle is none of those.
    [[nodiscard]] std::optional<u32> ecc_get_property(Marshaler& m, u32 h_object,
                                                      GuestAddr psz_property, GuestAddr pb_output,
                                                      u32 cb_output, GuestAddr pcb_result,
                                                      u32 flags);
    [[nodiscard]] std::optional<u32> ecc_set_property(Marshaler& m, u32 h_object,
                                                      GuestAddr psz_property, GuestAddr pb_input,
                                                      u32 cb_input, u32 flags);

    // Diffie-Hellman (bcrypt_dh.cpp). Each returns nullopt when the handle
    // is not a DH algorithm provider, key or secret.
    [[nodiscard]] std::optional<u32> dh_open_algorithm_provider(Marshaler& m, GuestAddr ph_algorithm,
                                                                const std::u16string& name, u32 flags);
    [[nodiscard]] std::optional<u32> dh_get_property(Marshaler& m, u32 h_object, GuestAddr psz_property,
                                                     GuestAddr pb_output, u32 cb_output,
                                                     GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<u32> dh_set_property(Marshaler& m, u32 h_object, GuestAddr psz_property,
                                                     GuestAddr pb_input, u32 cb_input, u32 flags);
    [[nodiscard]] std::optional<u32> dh_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                                          u32 length, u32 flags);
    [[nodiscard]] std::optional<u32> dh_finalize_key_pair(u32 h_key, u32 flags);
    [[nodiscard]] std::optional<u32> dh_export_key(Marshaler& m, u32 h_key, u32 h_export_key,
                                                   GuestAddr psz_blob_type, GuestAddr pb_output,
                                                   u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<u32> dh_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                                        GuestAddr psz_blob_type, GuestAddr ph_key,
                                                        GuestAddr pb_input, u32 cb_input, u32 flags);
    [[nodiscard]] std::optional<u32> dh_secret_agreement(Marshaler& m, u32 h_priv_key, u32 h_pub_key,
                                                         GuestAddr ph_secret, u32 flags);

    // RSA (bcrypt_rsa.cpp). Each returns nullopt when the handle is not an
    // RSA algorithm provider or key.
    [[nodiscard]] std::optional<u32> rsa_open_algorithm_provider(Marshaler& m, GuestAddr ph_algorithm,
                                                                 const std::u16string& name, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_get_property(Marshaler& m, u32 h_object, GuestAddr psz_property,
                                                      GuestAddr pb_output, u32 cb_output,
                                                      GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_set_property(Marshaler& m, u32 h_object, GuestAddr psz_property,
                                                      GuestAddr pb_input, u32 cb_input, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_generate_key_pair(Marshaler& m, u32 h_algorithm, GuestAddr ph_key,
                                                           u32 length, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_finalize_key_pair(u32 h_key, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_export_key(Marshaler& m, u32 h_key, u32 h_export_key,
                                                    GuestAddr psz_blob_type, GuestAddr pb_output,
                                                    u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_import_key_pair(Marshaler& m, u32 h_algorithm, u32 h_import_key,
                                                         GuestAddr psz_blob_type, GuestAddr ph_key,
                                                         GuestAddr pb_input, u32 cb_input, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_sign_hash(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                                   GuestAddr pb_input, u32 cb_input, GuestAddr pb_output,
                                                   u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<u32> rsa_verify_signature(Marshaler& m, u32 h_key, GuestAddr p_padding_info,
                                                          GuestAddr pb_hash, u32 cb_hash,
                                                          GuestAddr pb_signature, u32 cb_signature,
                                                          u32 flags);
    [[nodiscard]] std::optional<u32> rsa_crypt(Marshaler& m, bool encrypt, u32 h_key, GuestAddr pb_input,
                                               u32 cb_input, GuestAddr pb_padding_info, GuestAddr pb_output,
                                               u32 cb_output, GuestAddr pcb_result, u32 flags);
    [[nodiscard]] bool is_rsa_key(u32 handle) const;
    /// RSA algorithm pseudo-handles (BCRYPT_RSA_ALG_HANDLE, BCRYPT_RSA_SIGN_ALG_HANDLE).
    [[nodiscard]] static std::optional<AlgorithmContext> rsa_pseudo_alg(u32 handle);

private:
    u32 next_alg_handle_  = kAlgHandleBase;
    u32 next_hash_handle_ = kHashHandleBase;
    u32 next_key_handle_  = kKeyHandleBase;
    mutable std::recursive_mutex mutex_;
    std::unordered_map<u32, AlgorithmContext> algorithm_contexts_;
    std::unordered_map<u32, HashContext> hash_contexts_;
    std::unordered_map<u32, KeyContext> key_contexts_;
    std::unordered_map<u32, EccKeyContext> ecc_keys_;
    std::unordered_map<u32, EccSecretContext> ecc_secrets_;
    std::unordered_map<u32, DhKeyContext> dh_keys_;
    std::unordered_map<u32, DhSecretContext> dh_secrets_;
    std::unordered_map<u32, RsaKeyContext> rsa_keys_;
    u32 next_secret_handle_ = kSecretHandleBase;

    static u32 digest_length(AlgType alg);
    [[nodiscard]] static bool init_hash(HashContext& hc);
    [[nodiscard]] u32 aes_crypt(Marshaler& m, bool encrypt, u32 h_key, GuestAddr pb_input,
                                u32 cb_input, GuestAddr pb_padding_info, GuestAddr pb_iv,
                                u32 cb_iv, GuestAddr pb_output, u32 cb_output,
                                GuestAddr pcb_result, u32 flags);
    [[nodiscard]] std::optional<AlgorithmContext> lookup_alg(u32 handle) const;
    [[nodiscard]] bool is_valid_alg_handle(u32 handle) const;
    [[nodiscard]] AlgType alg_from_handle(u32 handle) const;
};

/// Create bcrypt.dll export thunks
DllExports create_bcrypt_thunks(BcryptManager& mgr);

/// Append the ECC exports (bcrypt_ecc.cpp): BCryptGenerateKeyPair,
/// FinalizeKeyPair, ExportKey, ImportKey, ImportKeyPair, SecretAgreement,
/// DeriveKey, DestroySecret, SignHash, VerifySignature.
void add_bcrypt_ecc_exports(DllExports& exports, BcryptManager& mgr);

} // namespace vitreo::winapi::bcrypt
