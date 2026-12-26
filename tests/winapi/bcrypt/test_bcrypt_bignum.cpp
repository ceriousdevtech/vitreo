/// @file test_bcrypt_bignum.cpp
/// @brief bcrypt_bignum: the multi-precision arithmetic behind the bcrypt DH
/// provider. Expected values are number-theoretic facts about published
/// constants (RFC 7919 ffdhe primes are safe primes with 2 a quadratic
/// residue, Carmichael numbers, Mersenne/Fermat numbers) or independent
/// 128-bit arithmetic - never values produced by this implementation. The
/// Windows cross-check of modular exponentiation is the DH probe replay in
/// test_bcrypt_ecc.cpp (shared secrets for fixed key pairs).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/system/bcrypt/bcrypt_bignum.hpp>

#include <random>
#include <string_view>

using namespace vitreo;
using namespace vitreo::winapi::bcrypt_bignum;

namespace {
namespace contract {
#include <winapi/system/bcrypt/dh_contract.inc>
}

using u128 = unsigned __int128;

BigNum bn(u64 v) { return BigNum::from_u64(v); }

BigNum pow2(usize k) {
    BigNum r;
    r.limbs.assign(k / 64 + 1, 0);
    r.limbs[k / 64] = u64(1) << (k % 64);
    return r;
}

u64 powmod_ref(u64 b, u64 e, u64 m) {
    u128 r = 1, x = b % m;
    for (; e; e >>= 1) {
        if (e & 1) r = r * x % m;
        x = x * x % m;
    }
    return static_cast<u64>(r);
}

} // namespace

TEST(BcryptBignum, BigEndianRoundTripAndBitLength) {
    const u8 raw[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
    const BigNum a = BigNum::from_be(raw, sizeof(raw));
    EXPECT_EQ(a.bit_length(), 65u);
    EXPECT_EQ(a.limbs.size(), 2u);
    EXPECT_EQ(a.limbs[0], 0x0203040506070809ull);
    const auto back = a.to_be(sizeof(raw));
    EXPECT_EQ(std::vector<u8>(raw, raw + sizeof(raw)), back);
    EXPECT_TRUE(BigNum::from_be(raw, 1).is_zero());
}

TEST(BcryptBignum, ArithmeticMatches128BitReference) {
    std::mt19937_64 rng(1234);
    for (int i = 0; i < 2000; ++i) {
        const u64 a = rng(), b = rng() | 1, m = (rng() >> 1) | 1;
        const u128 prod = u128(a) * b;
        const BigNum p = mul(bn(a), bn(b));
        EXPECT_EQ(p.limbs.size() > 0 ? p.limbs[0] : 0, static_cast<u64>(prod));
        EXPECT_EQ(p.limbs.size() > 1 ? p.limbs[1] : 0, static_cast<u64>(prod >> 64));
        BigNum q, r;
        divmod(p, bn(m), &q, &r);
        const u128 qq = prod / m;
        EXPECT_EQ(compare(add(mul(q, bn(m)), r), p), 0);
        EXPECT_EQ(q.limbs.size() > 0 ? q.limbs[0] : 0, static_cast<u64>(qq));
        EXPECT_EQ(r.limbs.empty() ? 0 : r.limbs[0], static_cast<u64>(prod % m));
        EXPECT_EQ(mod_u32(p, 4093u), static_cast<u32>(prod % 4093u));
        const Montgomery mont(bn(m));
        const u64 e = rng();
        const BigNum got = mont.pow(bn(a), bn(e), 64);
        EXPECT_EQ(got.limbs.empty() ? 0 : got.limbs[0], powmod_ref(a, e, m)) << a << "^" << e << " mod " << m;
    }
}

TEST(BcryptBignum, ExponentiationEdgeCases) {
    const Montgomery mont(bn(1000003));
    EXPECT_EQ(compare(mont.pow(bn(5), bn(0)), bn(1)), 0);
    EXPECT_TRUE(mont.pow(bn(0), bn(7)).is_zero());
    EXPECT_TRUE(mont.pow(bn(1000003), bn(7)).is_zero());                 // base == m
    EXPECT_EQ(compare(mont.pow(bn(1000004), bn(3)), bn(1)), 0);          // base > m
    EXPECT_EQ(compare(mont.pow(bn(2), bn(1000002)), bn(1)), 0);          // Fermat
}

TEST(BcryptBignum, RfcSafePrimesSatisfyEulerCriterion) {
    // RFC 7919 / RFC 3526 primes: p and (p-1)/2 prime, p = 7 mod 8 so 2 is a
    // quadratic residue: 2^((p-1)/2) = 1 and 2^(p-1) = 1 (mod p).
    struct P { const u8* data; usize size; } primes[] = {
        {contract::kDhFfdhe2048Prime, sizeof(contract::kDhFfdhe2048Prime)},
        {contract::kDhFfdhe3072Prime, sizeof(contract::kDhFfdhe3072Prime)},
        {contract::kDhFfdhe4096Prime, sizeof(contract::kDhFfdhe4096Prime)},
        {contract::kDhModp2048Prime, sizeof(contract::kDhModp2048Prime)},
    };
    for (const auto& pr : primes) {
        const BigNum p = BigNum::from_be(pr.data, pr.size);
        EXPECT_EQ(p.bit_length(), pr.size * 8);
        EXPECT_EQ(mod_u32(p, 8), 7u);
        const BigNum q = sub(p, bn(1));
        BigNum half;
        divmod(q, bn(2), &half, nullptr);
        const Montgomery mont(p);
        EXPECT_EQ(compare(mont.pow(bn(2), half), bn(1)), 0);
        EXPECT_EQ(compare(mont.pow(bn(2), q), bn(1)), 0);
        // 3^(p-1) = 1 too, while 3 is a non-residue here or not: (+-1).
        const BigNum e3 = mont.pow(bn(3), half);
        EXPECT_TRUE(compare(e3, bn(1)) == 0 || compare(e3, q) == 0);
    }
}

TEST(BcryptBignum, PrimalityKnownValues) {
    const BigNum ff = BigNum::from_be(contract::kDhFfdhe2048Prime, sizeof(contract::kDhFfdhe2048Prime));
    EXPECT_TRUE(is_probable_prime(ff, 20));
    BigNum half;
    divmod(sub(ff, bn(1)), bn(2), &half, nullptr);
    EXPECT_TRUE(is_probable_prime(half, 20));             // safe prime
    EXPECT_FALSE(is_probable_prime(mul(ff, bn(3)), 20));  // composite
    EXPECT_FALSE(is_probable_prime(add(ff, bn(1)), 20));  // even
    EXPECT_TRUE(is_probable_prime(sub(pow2(127), bn(1)), 20));   // M127
    EXPECT_TRUE(is_probable_prime(sub(pow2(521), bn(1)), 20));   // M521
    EXPECT_FALSE(is_probable_prime(add(pow2(128), bn(1)), 20));  // F7 = 59649589127497217 * ...
    EXPECT_FALSE(is_probable_prime(sub(pow2(67), bn(1)), 20));   // 193707721 * 761838257287
    for (u64 carmichael : {561ull, 41041ull, 825265ull, 321197185ull, 5394826801ull})
        EXPECT_FALSE(is_probable_prime(bn(carmichael), 20)) << carmichael;
    for (u64 prime : {2ull, 3ull, 4093ull, 4099ull, 1000003ull, 2147483647ull, 18446744073709551557ull})
        EXPECT_TRUE(is_probable_prime(bn(prime), 20)) << prime;
    EXPECT_FALSE(is_probable_prime(bn(1), 20));
    EXPECT_FALSE(is_probable_prime(bn(0), 20));
}

TEST(BcryptBignum, GeneratedDsaGroupHasTheRequestedStructure) {
    for (auto [pbits, qbits] : {std::pair<usize, usize>{512, 160}, {1088, 256}}) {
        const DsaGroup grp = generate_dsa_group(pbits, qbits);
        EXPECT_EQ(grp.p.bit_length(), pbits);
        EXPECT_EQ(grp.q.bit_length(), qbits);
        EXPECT_TRUE(is_probable_prime(grp.p, 20));
        EXPECT_TRUE(is_probable_prime(grp.q, 20));
        BigNum r;
        divmod(sub(grp.p, bn(1)), grp.q, nullptr, &r);
        EXPECT_TRUE(r.is_zero());
        const Montgomery mont(grp.p);
        EXPECT_NE(compare(grp.g, bn(1)), 0);
        EXPECT_EQ(compare(mont.pow(grp.g, grp.q), bn(1)), 0);  // g has order q
    }
}

TEST(BcryptBignum, RandomRangeStaysInBounds) {
    const BigNum lo = bn(5), hi = add(pow2(200), bn(3));
    for (int i = 0; i < 200; ++i) {
        const BigNum r = random_range(lo, hi);
        EXPECT_GE(compare(r, lo), 0);
        EXPECT_LE(compare(r, hi), 0);
    }
    EXPECT_EQ(compare(random_range(bn(9), bn(9)), bn(9)), 0);
}
