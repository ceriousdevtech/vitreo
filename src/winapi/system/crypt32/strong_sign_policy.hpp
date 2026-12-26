// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "x509_parse.hpp"

#include <array>
#include <string_view>

namespace vitreo::winapi {
class Marshaler;
}

namespace vitreo::winapi::inline crypt32 {

enum class StrongKeyAlgorithm : u8 { Unknown, Rsa, Dsa, Ecdsa };
enum class StrongHashAlgorithm : u8 { Unknown, Md5, Sha1, Sha256, Sha384, Sha512 };

/// Metadata of a cryptographically verified signature. `key` describes the
/// actual issuer or delegated responder that verified it, and `signature`
/// describes the AlgorithmIdentifier of the signed object.
struct StrongSignature {
    StrongKeyAlgorithm key{StrongKeyAlgorithm::Unknown};
    StrongKeyAlgorithm signature{StrongKeyAlgorithm::Unknown};
    StrongHashAlgorithm hash{StrongHashAlgorithm::Unknown};
    u32 key_bits{0};
};

[[nodiscard]] StrongSignature strong_signature(std::string_view signature_oid,
                                                 const x509::PublicKeyInfo& key);

/// A normalized CERT_STRONG_SIGN_PARA. OID and serialized policies use the
/// same matching rules once their lists have been decoded.
struct StrongSignPolicy {
    std::array<u32, 4> allowed_hashes{};
    std::array<u32, 4> minimum_bits{};
    bool check_key_sizes{false};
    bool disable_end_check{false};
    bool check_crl{false};
    bool check_ocsp{false};

    [[nodiscard]] bool accepts_key(const x509::PublicKeyInfo& key) const;
    [[nodiscard]] bool accepts_signature(const StrongSignature& signature) const;
};

/// Returns zero for a decoded policy, otherwise the Win32 error/HRESULT.
[[nodiscard]] u32 read_strong_sign_policy(Marshaler& m, GuestAddr address,
                                           u32 flags, StrongSignPolicy& out);

} // namespace vitreo::winapi::crypt32
