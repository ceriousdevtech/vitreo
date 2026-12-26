// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file bcrypt_digest.hpp
/// @brief Hash and HMAC primitives behind the bcrypt KDFs (BCryptDeriveKey).
///
/// The CNG hash algorithm identifiers a KDF accepts (KDF_HASH_ALGORITHM):
/// MD2, MD4, MD5, SHA1, SHA256, SHA384, SHA512, SHA3-256, SHA3-384,
/// SHA3-512 (tools/oracle_probe/bcrypt_ecdh_probe.expected, hash.* lines).

#include <vitreo/common.hpp>

#include <array>
#include <optional>
#include <string_view>
#include <vector>

namespace vitreo::winapi::bcrypt_digest {

enum class DigestId : u8 { MD2, MD4, MD5, SHA1, SHA256, SHA384, SHA512, SHA3_256, SHA3_384, SHA3_512 };

/// CNG algorithm identifier (exact, case-sensitive) -> digest.
[[nodiscard]] std::optional<DigestId> digest_from_cng_name(std::u16string_view name);

[[nodiscard]] usize digest_size(DigestId id);
[[nodiscard]] usize digest_block_size(DigestId id);

/// Incremental hash over any DigestId.
class Digest {
public:
    explicit Digest(DigestId id);
    ~Digest();
    Digest(const Digest&) = delete;
    Digest& operator=(const Digest&) = delete;
    void update(const u8* data, usize size);
    void update(const std::vector<u8>& data) { update(data.data(), data.size()); }
    [[nodiscard]] std::vector<u8> finish();

private:
    struct State;
    DigestId id_;
    State* state_;
};

[[nodiscard]] std::vector<u8> hash(DigestId id, const std::vector<u8>& data);

/// RFC 2104 HMAC over any DigestId; `message` is the concatenation of parts.
class Hmac {
public:
    Hmac(DigestId id, const u8* key, usize key_size);
    void update(const u8* data, usize size) { inner_.update(data, size); }
    void update(const std::vector<u8>& data) { inner_.update(data); }
    [[nodiscard]] std::vector<u8> finish();

private:
    DigestId id_;
    std::vector<u8> opad_key_;
    Digest inner_;
};

[[nodiscard]] std::vector<u8> hmac(DigestId id, const std::vector<u8>& key, const std::vector<u8>& data);

} // namespace vitreo::winapi::bcrypt_digest
