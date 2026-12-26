// SPDX-License-Identifier: LGPL-2.1-only

#include "strong_sign_policy.hpp"

#include "crypt32_internal.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>

namespace vitreo::winapi::inline crypt32 {
namespace {

using Key = StrongKeyAlgorithm;
using Hash = StrongHashAlgorithm;

constexpr u32 kSerializedInfo = 1; // CERT_STRONG_SIGN_SERIALIZED_INFO_CHOICE
constexpr u32 kOidInfo = 2;        // CERT_STRONG_SIGN_OID_INFO_CHOICE
constexpr u32 kCheckCrl = 1;       // CERT_STRONG_SIGN_ENABLE_CRL_CHECK
constexpr u32 kCheckOcsp = 2;      // CERT_STRONG_SIGN_ENABLE_OCSP_CHECK
constexpr u32 kDisableEndCheck = 1; // CERT_CHAIN_STRONG_SIGN_DISABLE_END_CHECK_FLAG
constexpr std::string_view kStrongSignOs1 = "1.3.6.1.4.1.311.72.1.1";
constexpr std::string_view kStrongKeyOs1 = "1.3.6.1.4.1.311.72.2.1";

constexpr u32 mask(Hash hash) {
    return 1u << static_cast<u8>(hash);
}

Key key_from_name(std::string_view name) {
    if (name == "RSA") return Key::Rsa;
    if (name == "DSA") return Key::Dsa;
    if (name == "ECDSA") return Key::Ecdsa;
    return Key::Unknown;
}

Hash hash_from_name(std::string_view name) {
    if (name == "MD5") return Hash::Md5;
    if (name == "SHA1") return Hash::Sha1;
    if (name == "SHA256") return Hash::Sha256;
    if (name == "SHA384") return Hash::Sha384;
    if (name == "SHA512") return Hash::Sha512;
    return Hash::Unknown;
}

Key key_from_oid(std::string_view oid) {
    if (oid == "1.2.840.113549.1.1.1") return Key::Rsa;
    if (oid == "1.2.840.10040.4.1") return Key::Dsa;
    if (oid == "1.2.840.10045.2.1") return Key::Ecdsa;
    return Key::Unknown;
}

bool accepts_key(const StrongSignPolicy& policy, Key key, u32 bits) {
    if (!policy.check_key_sizes) return true;
    const u32 minimum = policy.minimum_bits[static_cast<usize>(key)];
    return minimum != 0 && bits >= minimum;
}

// The documented serialized identifiers use ASCII CNG names. Leave any
// other UTF-16 code unit invalid so it cannot match a recognized name.
std::optional<std::string> read_list(Marshaler& m, GuestAddr address) {
    std::string list;
    if (address == 0) return list;
    for (usize i = 0; i < 32768; ++i) {
        const auto unit = m.read_u16(address + 2 * i);
        if (unit.is_err()) return std::nullopt;
        u16 ch = unit.value();
        if (ch == 0) return list;
        if (ch >= 'a' && ch <= 'z') ch = static_cast<u16>(ch - 'a' + 'A');
        list.push_back(ch <= 0x7f ? static_cast<char>(ch) : '\x7f');
    }
    return std::nullopt;
}

template <typename Add>
void parse_pairs(std::string_view list, Add add) {
    while (!list.empty()) {
        const auto end = list.find(';');
        const auto pair = list.substr(0, end);
        const auto slash = pair.find('/');
        if (slash != std::string_view::npos) {
            const auto key = key_from_name(pair.substr(0, slash));
            if (key != Key::Unknown) add(static_cast<usize>(key), pair.substr(slash + 1));
        }
        if (end == std::string_view::npos) break;
        list.remove_prefix(end + 1);
    }
}

} // namespace

StrongSignature strong_signature(std::string_view oid, const x509::PublicKeyInfo& key) {
    // Signature OIDs from wincrypt.h. Signature scheme is taken from the
    // signed object's algorithm, rather than inferred from its signer key.
    struct Mapping { std::string_view oid; Key key; Hash hash; };
    constexpr Mapping mappings[] = {
        {"1.2.840.113549.1.1.4", Key::Rsa, Hash::Md5},
        {"1.2.840.113549.1.1.5", Key::Rsa, Hash::Sha1},
        {"1.3.14.3.2.29", Key::Rsa, Hash::Sha1},
        {"1.2.840.113549.1.1.11", Key::Rsa, Hash::Sha256},
        {"1.2.840.113549.1.1.12", Key::Rsa, Hash::Sha384},
        {"1.2.840.113549.1.1.13", Key::Rsa, Hash::Sha512},
        {"1.2.840.10040.4.3", Key::Dsa, Hash::Sha1},
        {"1.3.14.3.2.27", Key::Dsa, Hash::Sha1},
        {"2.16.840.1.101.3.4.3.2", Key::Dsa, Hash::Sha256},
        {"1.2.840.10045.4.1", Key::Ecdsa, Hash::Sha1},
        {"1.2.840.10045.4.3.2", Key::Ecdsa, Hash::Sha256},
        {"1.2.840.10045.4.3.3", Key::Ecdsa, Hash::Sha384},
        {"1.2.840.10045.4.3.4", Key::Ecdsa, Hash::Sha512},
    };
    const Key signer = key_from_oid(key.algorithm.oid);
    for (const auto& mapping : mappings) {
        if (mapping.oid == oid) {
            return {signer, mapping.key, mapping.hash, x509::public_key_bit_length(key)};
        }
    }
    return {};
}

bool StrongSignPolicy::accepts_key(const x509::PublicKeyInfo& key) const {
    return crypt32::accepts_key(*this, key_from_oid(key.algorithm.oid),
                               x509::public_key_bit_length(key));
}

bool StrongSignPolicy::accepts_signature(const StrongSignature& value) const {
    return value.signature != Key::Unknown && value.signature == value.key &&
           (allowed_hashes[static_cast<usize>(value.signature)] & mask(value.hash)) != 0 &&
           crypt32::accepts_key(*this, value.key, value.key_bits);
}

u32 read_strong_sign_policy(Marshaler& m, GuestAddr address, u32 flags,
                            StrongSignPolicy& out) {
    const u32 pointer_size = m.cpu_is_64bit() ? 8 : 4;
    const auto size = m.read_u32(address);
    const auto choice = m.read_u32(address + 4);
    const auto info = m.read_ptr(address + 8);
    if (size.is_err() || choice.is_err() || info.is_err() ||
        size.value() != 8 + pointer_size) return err::kEInvalidArg;
    out.disable_end_check = (flags & kDisableEndCheck) != 0;
    if (choice.value() == kOidInfo) {
        if (info.value() == 0) {
            raise_access_violation(m, 0, false);
            return err::kEInvalidArg;
        }
        const auto oid = m.read_ansi_string(info.value(), 256);
        if (oid.is_err()) return err::kEInvalidArg;
        if (oid.value() != kStrongSignOs1 && oid.value() != kStrongKeyOs1) {
            return error_codes::ERROR_NOT_SUPPORTED;
        }
        const u32 hashes = mask(Hash::Sha256) | mask(Hash::Sha384) | mask(Hash::Sha512) |
            (oid.value() == kStrongKeyOs1 ? mask(Hash::Sha1) : 0);
        out.allowed_hashes[static_cast<usize>(Key::Rsa)] = hashes;
        out.allowed_hashes[static_cast<usize>(Key::Ecdsa)] = hashes;
        out.minimum_bits[static_cast<usize>(Key::Rsa)] = 2047;
        out.minimum_bits[static_cast<usize>(Key::Ecdsa)] = 256;
        out.check_key_sizes = out.check_crl = out.check_ocsp = true;
        return 0;
    }
    if (choice.value() != kSerializedInfo) return err::kEInvalidArg;
    if (info.value() == 0) return err::kEInvalidArg;
    const auto options = m.read_u32(info.value());
    const auto signatures = m.read_ptr(info.value() + pointer_size);
    const auto keys = m.read_ptr(info.value() + 2 * pointer_size);
    if (options.is_err() || signatures.is_err() || keys.is_err()) return err::kEInvalidArg;
    const auto sign_list = read_list(m, signatures.value());
    const auto key_list = read_list(m, keys.value());
    if (!sign_list || !key_list) return err::kEInvalidArg;

    out.check_crl = (options.value() & kCheckCrl) != 0;
    out.check_ocsp = (options.value() & kCheckOcsp) != 0;
    out.check_key_sizes = keys.value() != 0;
    parse_pairs(*sign_list, [&](usize key, std::string_view name) {
        const auto hash = hash_from_name(name);
        if (hash != Hash::Unknown) out.allowed_hashes[key] |= mask(hash);
    });
    parse_pairs(*key_list, [&](usize key, std::string_view value) {
        u32 bits = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), bits);
        if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() && bits != 0) {
            out.minimum_bits[key] = std::max(out.minimum_bits[key], bits);
        }
    });
    return 0;
}

} // namespace vitreo::winapi::crypt32
