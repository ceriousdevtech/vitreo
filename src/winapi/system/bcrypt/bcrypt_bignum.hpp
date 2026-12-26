// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file bcrypt_bignum.hpp
/// @brief Unsigned multi-precision integers for the bcrypt Diffie-Hellman
/// provider: Montgomery modular exponentiation (64-bit limbs, fixed-window
/// with constant-time table selection), Miller-Rabin primality, and the
/// FIPS 186-style group generation BCryptFinalizeKeyPair performs for key
/// sizes without a standard group.
///
/// The macOS SDK has no public bignum or finite-field DH API, so this is a
/// small self-contained implementation (no third-party code).

#include <vitreo/common.hpp>

#include <optional>
#include <vector>

namespace vitreo::winapi::bcrypt_bignum {

/// Little-endian 64-bit limbs; no leading-zero normalisation is required.
struct BigNum {
    std::vector<u64> limbs;

    [[nodiscard]] static BigNum from_be(const u8* data, usize size);
    [[nodiscard]] static BigNum from_be(const std::vector<u8>& v) { return from_be(v.data(), v.size()); }
    [[nodiscard]] static BigNum from_u64(u64 v);
    /// Big-endian, exactly `size` bytes (high bits beyond `size` dropped).
    [[nodiscard]] std::vector<u8> to_be(usize size) const;

    [[nodiscard]] usize bit_length() const;
    [[nodiscard]] bool is_zero() const;
    [[nodiscard]] bool is_odd() const { return !limbs.empty() && (limbs[0] & 1); }
    [[nodiscard]] bool bit(usize i) const;
};

[[nodiscard]] int compare(const BigNum& a, const BigNum& b);
[[nodiscard]] BigNum add(const BigNum& a, const BigNum& b);
/// a - b; requires a >= b.
[[nodiscard]] BigNum sub(const BigNum& a, const BigNum& b);
[[nodiscard]] BigNum add_u64(const BigNum& a, u64 v);
[[nodiscard]] BigNum sub_u64(const BigNum& a, u64 v);
[[nodiscard]] BigNum mul(const BigNum& a, const BigNum& b);
/// Quotient and remainder; `d` must be non-zero.
void divmod(const BigNum& a, const BigNum& d, BigNum* quotient, BigNum* remainder);
[[nodiscard]] BigNum mod(const BigNum& a, const BigNum& m);
[[nodiscard]] u32 mod_u32(const BigNum& a, u32 m);

/// Montgomery arithmetic modulo an odd modulus.
class Montgomery {
public:
    explicit Montgomery(const BigNum& odd_modulus);
    /// base^exp mod m. `base` may be >= m. The exponent is processed over
    /// max(exp_bits, exp.bit_length()) bits with constant-time window
    /// selection, so its value does not steer memory access.
    [[nodiscard]] BigNum pow(const BigNum& base, const BigNum& exp, usize exp_bits = 0) const;
    [[nodiscard]] const BigNum& modulus() const { return m_; }

private:
    using Limbs = std::vector<u64>;
    void mont_mul(const u64* a, const u64* b, u64* out) const;
    Limbs to_mont(const BigNum& a) const;

    BigNum m_;
    usize n_;
    u64 m_inv_;  // -m^-1 mod 2^64
    Limbs r2_;   // R^2 mod m
    Limbs one_;  // R mod m
};

/// a mod m for a 64-bit m (m != 0).
[[nodiscard]] u64 mod_u64(const BigNum& a, u64 m);
/// a^-1 mod m for an odd modulus m (binary extended Euclid, no division);
/// nullopt when gcd(a, m) != 1.
[[nodiscard]] std::optional<BigNum> mod_inverse_odd(const BigNum& a, const BigNum& odd_m);
/// e^-1 mod m for a 64-bit e and any m > 1: d = (1 + k*m) / e with
/// k = -(m^-1 mod e). nullopt when gcd(e, m) != 1 or e < 2.
[[nodiscard]] std::optional<BigNum> mod_inverse_u64(u64 e, const BigNum& m);
/// base^exp mod m for any m > 0 (even moduli included; not constant time).
[[nodiscard]] BigNum pow_mod(const BigNum& base, const BigNum& exp, const BigNum& m);

/// Cryptographically secure random bytes (CCRandomGenerateBytes).
void random_bytes(u8* out, usize size);
/// Uniform in [lo, hi]; requires lo <= hi.
[[nodiscard]] BigNum random_range(const BigNum& lo, const BigNum& hi);
/// Uniform `bits`-bit value (top bits may be zero).
[[nodiscard]] BigNum random_bits(usize bits);

/// Miller-Rabin with `rounds` random bases (after small-prime trial division).
[[nodiscard]] bool is_probable_prime(const BigNum& n, int rounds);

/// A FIPS 186-style DH group: prime q of `q_bits`, prime p = 2kq + 1 of
/// exactly `p_bits`, g = h^((p-1)/q) mod p of order q.
struct DsaGroup {
    BigNum p, q, g;
};
[[nodiscard]] DsaGroup generate_dsa_group(usize p_bits, usize q_bits);

} // namespace vitreo::winapi::bcrypt_bignum
