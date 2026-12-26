// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file bcrypt_kdf.hpp
/// @brief BCryptDeriveKey over an agreed secret (BCRYPT_SECRET_HANDLE) for
/// every KDF - HASH, HMAC, TLS_PRF, SP800_56A_CONCAT, TRUNCATE (raw), HKDF -
/// and the HKDF secret properties. Shared by the ECDH (bcrypt_ecc.cpp) and
/// DH (bcrypt_dh.cpp) providers.

#include <vitreo/common.hpp>
#include "bcrypt_digest.hpp"

#include <optional>
#include <vector>
#include "winapi/fwd.hpp"

namespace vitreo::winapi::bcrypt_kdf {

struct Secret {
    std::vector<u8> z;                     // the shared secret, big-endian, field size
    bcrypt_digest::DigestId concat_digest = bcrypt_digest::DigestId::SHA256;  // SP800_56A_CONCAT hash
    bool consumed = false;                 // a successful SP800_56A_CONCAT consumes it
    std::optional<bcrypt_digest::DigestId> hkdf_hash;
    bool hkdf_finalized = false;
    std::vector<u8> hkdf_prk;
};

/// BCryptDeriveKey on `s`; the handle is already validated.
[[nodiscard]] u32 derive_key(Marshaler& m, Secret& s, GuestAddr psz_kdf, GuestAddr p_parameter_list,
                             GuestAddr pb_derived_key, u32 cb_derived_key, GuestAddr pcb_result, u32 flags);

/// BCryptSetProperty(HkdfHashAlgorithm / HkdfSaltAndFinalize /
/// HkdfPrkAndFinalize) on a secret whose provider supports HKDF; nullopt
/// when `prop` is none of them.
[[nodiscard]] std::optional<u32> hkdf_set_property(Marshaler& m, Secret& s, std::u16string_view prop,
                                                   GuestAddr pb_input, u32 cb_input, u32 flags);

} // namespace vitreo::winapi::bcrypt_kdf
