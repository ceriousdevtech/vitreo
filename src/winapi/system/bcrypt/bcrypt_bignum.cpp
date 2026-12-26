// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_bignum.cpp
/// @brief Multi-precision arithmetic for the bcrypt DH provider (see header).

#include "bcrypt_bignum.hpp"

#include <CommonCrypto/CommonRandom.h>

#include <algorithm>
#include <cstdlib>

namespace vitreo::winapi::bcrypt_bignum {

namespace {

using u128 = unsigned __int128;

void trim(BigNum& a) {
    while (!a.limbs.empty() && a.limbs.back() == 0) a.limbs.pop_back();
}

/// Odd primes below 4096 for trial division.
const std::vector<u32>& small_primes() {
    static const std::vector<u32> primes = [] {
        constexpr u32 kLimit = 4096;
        std::vector<bool> composite(kLimit, false);
        std::vector<u32> out;
        for (u32 i = 3; i < kLimit; i += 2) {
            if (composite[i]) continue;
            out.push_back(i);
            for (u32 j = i * i; j < kLimit; j += 2 * i) composite[j] = true;
        }
        return out;
    }();
    return primes;
}

} // namespace

// -----------------------------------------------------------------------------
// BigNum
// -----------------------------------------------------------------------------

BigNum BigNum::from_be(const u8* data, usize size) {
    BigNum r;
    r.limbs.assign((size + 7) / 8, 0);
    for (usize i = 0; i < size; ++i) {
        const usize bit = (size - 1 - i) * 8;
        r.limbs[bit / 64] |= u64(data[i]) << (bit % 64);
    }
    trim(r);
    return r;
}

BigNum BigNum::from_u64(u64 v) {
    BigNum r;
    if (v) r.limbs.push_back(v);
    return r;
}

std::vector<u8> BigNum::to_be(usize size) const {
    std::vector<u8> out(size, 0);
    for (usize i = 0; i < size; ++i) {
        const usize bit = (size - 1 - i) * 8;
        if (bit / 64 < limbs.size()) out[i] = static_cast<u8>(limbs[bit / 64] >> (bit % 64));
    }
    return out;
}

usize BigNum::bit_length() const {
    for (usize i = limbs.size(); i-- > 0;) {
        if (limbs[i]) return i * 64 + (64 - static_cast<usize>(__builtin_clzll(limbs[i])));
    }
    return 0;
}

bool BigNum::is_zero() const {
    return std::all_of(limbs.begin(), limbs.end(), [](u64 v) { return v == 0; });
}

bool BigNum::bit(usize i) const {
    return i / 64 < limbs.size() && ((limbs[i / 64] >> (i % 64)) & 1);
}

int compare(const BigNum& a, const BigNum& b) {
    const usize n = std::max(a.limbs.size(), b.limbs.size());
    for (usize i = n; i-- > 0;) {
        const u64 x = i < a.limbs.size() ? a.limbs[i] : 0;
        const u64 y = i < b.limbs.size() ? b.limbs[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

BigNum add(const BigNum& a, const BigNum& b) {
    BigNum r;
    const usize n = std::max(a.limbs.size(), b.limbs.size());
    r.limbs.resize(n + 1, 0);
    u64 carry = 0;
    for (usize i = 0; i < n; ++i) {
        const u128 t = u128(i < a.limbs.size() ? a.limbs[i] : 0) + (i < b.limbs.size() ? b.limbs[i] : 0) + carry;
        r.limbs[i] = static_cast<u64>(t);
        carry = static_cast<u64>(t >> 64);
    }
    r.limbs[n] = carry;
    trim(r);
    return r;
}

BigNum sub(const BigNum& a, const BigNum& b) {
    BigNum r = a;
    u64 borrow = 0;
    for (usize i = 0; i < r.limbs.size(); ++i) {
        const u64 y = i < b.limbs.size() ? b.limbs[i] : 0;
        const u128 t = u128(r.limbs[i]) - y - borrow;
        r.limbs[i] = static_cast<u64>(t);
        borrow = static_cast<u64>(t >> 127);
    }
    trim(r);
    return r;
}

BigNum add_u64(const BigNum& a, u64 v) { return add(a, BigNum::from_u64(v)); }
BigNum sub_u64(const BigNum& a, u64 v) { return sub(a, BigNum::from_u64(v)); }

BigNum mul(const BigNum& a, const BigNum& b) {
    BigNum r;
    r.limbs.assign(a.limbs.size() + b.limbs.size(), 0);
    for (usize i = 0; i < a.limbs.size(); ++i) {
        u64 carry = 0;
        for (usize j = 0; j < b.limbs.size(); ++j) {
            const u128 t = u128(a.limbs[i]) * b.limbs[j] + r.limbs[i + j] + carry;
            r.limbs[i + j] = static_cast<u64>(t);
            carry = static_cast<u64>(t >> 64);
        }
        r.limbs[i + b.limbs.size()] = carry;
    }
    trim(r);
    return r;
}

void divmod(const BigNum& a, const BigNum& d, BigNum* quotient, BigNum* remainder) {
    const usize bits = a.bit_length();
    const usize dn = d.limbs.size() + 1;
    std::vector<u64> r(dn, 0), dd(d.limbs);
    dd.resize(dn, 0);
    BigNum q;
    q.limbs.assign((bits + 63) / 64, 0);
    for (usize bit = bits; bit-- > 0;) {
        // r = (r << 1) | a.bit
        u64 carry = a.bit(bit) ? 1 : 0;
        for (usize i = 0; i < dn; ++i) {
            const u64 next = r[i] >> 63;
            r[i] = (r[i] << 1) | carry;
            carry = next;
        }
        bool ge = true;
        for (usize i = dn; i-- > 0;) {
            if (r[i] != dd[i]) {
                ge = r[i] > dd[i];
                break;
            }
        }
        if (ge) {
            u64 borrow = 0;
            for (usize i = 0; i < dn; ++i) {
                const u128 t = u128(r[i]) - dd[i] - borrow;
                r[i] = static_cast<u64>(t);
                borrow = static_cast<u64>(t >> 127);
            }
            q.limbs[bit / 64] |= u64(1) << (bit % 64);
        }
    }
    if (quotient) {
        trim(q);
        *quotient = std::move(q);
    }
    if (remainder) {
        remainder->limbs = std::move(r);
        trim(*remainder);
    }
}

BigNum mod(const BigNum& a, const BigNum& m) {
    BigNum r;
    divmod(a, m, nullptr, &r);
    return r;
}

u32 mod_u32(const BigNum& a, u32 m) {
    u64 r = 0;
    for (usize i = a.limbs.size(); i-- > 0;) r = static_cast<u64>(((u128(r) << 64) | a.limbs[i]) % m);
    return static_cast<u32>(r);
}

u64 mod_u64(const BigNum& a, u64 m) {
    u128 r = 0;
    for (usize i = a.limbs.size(); i-- > 0;) r = ((r << 64) | a.limbs[i]) % m;
    return static_cast<u64>(r);
}

namespace {
/// a = a / 2 (in place).
void half(BigNum& a) {
    for (usize i = 0; i < a.limbs.size(); ++i)
        a.limbs[i] = (a.limbs[i] >> 1) | (i + 1 < a.limbs.size() ? (a.limbs[i + 1] << 63) : 0);
    trim(a);
}
/// (a - b) mod m for a, b in [0, m).
BigNum sub_mod(const BigNum& a, const BigNum& b, const BigNum& m) {
    return compare(a, b) >= 0 ? sub(a, b) : sub(add(a, m), b);
}
} // namespace

std::optional<BigNum> mod_inverse_odd(const BigNum& a, const BigNum& m) {
    if (!m.is_odd()) return std::nullopt;
    const BigNum one = BigNum::from_u64(1);
    if (compare(m, one) == 0) return std::nullopt;
    BigNum u = mod(a, m), v = m, x1 = one, x2;
    x2.limbs.clear();
    while (!u.is_zero() && compare(u, one) != 0 && compare(v, one) != 0) {
        while (!u.is_odd()) {
            half(u);
            if (x1.is_odd()) x1 = add(x1, m);
            half(x1);
        }
        while (!v.is_odd()) {
            half(v);
            if (x2.is_odd()) x2 = add(x2, m);
            half(x2);
        }
        if (compare(u, v) >= 0) {
            u = sub(u, v);
            x1 = sub_mod(x1, x2, m);
        } else {
            v = sub(v, u);
            x2 = sub_mod(x2, x1, m);
        }
    }
    if (compare(u, one) == 0) return mod(x1, m);
    if (compare(v, one) == 0) return mod(x2, m);
    return std::nullopt;  // u reached 0: gcd(a, m) = v > 1
}

std::optional<BigNum> mod_inverse_u64(u64 e, const BigNum& m) {
    if (e < 2 || m.bit_length() < 2) return std::nullopt;
    // x = (m mod e)^-1 mod e by the extended Euclidean algorithm.
    using i128 = __int128;
    i128 r0 = static_cast<i128>(e), r1 = static_cast<i128>(mod_u64(m, e));
    i128 t0 = 0, t1 = 1;
    while (r1 != 0) {
        const i128 q = r0 / r1;
        const i128 r2 = r0 - q * r1;
        r0 = r1;
        r1 = r2;
        const i128 t2 = t0 - q * t1;
        t0 = t1;
        t1 = t2;
    }
    if (r0 != 1) return std::nullopt;
    i128 x = t0 % static_cast<i128>(e);
    if (x < 0) x += static_cast<i128>(e);
    // e*d = 1 + k*m with k = e - x (k*m == -1 mod e).
    const u64 k = static_cast<u64>(static_cast<i128>(e) - x);
    BigNum num = add_u64(mul(BigNum::from_u64(k), m), 1);
    BigNum d, rem;
    divmod(num, BigNum::from_u64(e), &d, &rem);
    if (!rem.is_zero()) return std::nullopt;
    return mod(d, m);
}

BigNum pow_mod(const BigNum& base, const BigNum& exp, const BigNum& m) {
    if (m.is_odd()) return Montgomery(m).pow(base, exp);
    BigNum result = mod(BigNum::from_u64(1), m), b = mod(base, m);
    for (usize i = exp.bit_length(); i-- > 0;) {
        result = mod(mul(result, result), m);
        if (exp.bit(i)) result = mod(mul(result, b), m);
    }
    return result;
}

// -----------------------------------------------------------------------------
// Montgomery
// -----------------------------------------------------------------------------

Montgomery::Montgomery(const BigNum& odd_modulus) : m_(odd_modulus) {
    trim(m_);
    n_ = m_.limbs.size();
    // Newton iteration for m^-1 mod 2^64 (m odd).
    u64 inv = 1;
    for (int i = 0; i < 6; ++i) inv *= 2 - m_.limbs[0] * inv;
    m_inv_ = ~inv + 1;
    BigNum r2;
    r2.limbs.assign(2 * n_ + 1, 0);
    r2.limbs[2 * n_] = 1;  // 2^(128n)
    r2 = mod(r2, m_);
    r2_ = r2.limbs;
    r2_.resize(n_, 0);
    BigNum r1;
    r1.limbs.assign(n_ + 1, 0);
    r1.limbs[n_] = 1;  // 2^(64n)
    r1 = mod(r1, m_);
    one_ = r1.limbs;
    one_.resize(n_, 0);
}

void Montgomery::mont_mul(const u64* a, const u64* b, u64* out) const {
    const usize n = n_;
    const u64* m = m_.limbs.data();
    std::vector<u64> t(n + 2, 0);
    for (usize i = 0; i < n; ++i) {
        u64 c = 0;
        for (usize j = 0; j < n; ++j) {
            const u128 s = u128(t[j]) + u128(a[j]) * b[i] + c;
            t[j] = static_cast<u64>(s);
            c = static_cast<u64>(s >> 64);
        }
        u128 s = u128(t[n]) + c;
        t[n] = static_cast<u64>(s);
        t[n + 1] = static_cast<u64>(s >> 64);
        const u64 q = t[0] * m_inv_;
        s = u128(t[0]) + u128(q) * m[0];
        c = static_cast<u64>(s >> 64);
        for (usize j = 1; j < n; ++j) {
            s = u128(t[j]) + u128(q) * m[j] + c;
            t[j - 1] = static_cast<u64>(s);
            c = static_cast<u64>(s >> 64);
        }
        s = u128(t[n]) + c;
        t[n - 1] = static_cast<u64>(s);
        t[n] = t[n + 1] + static_cast<u64>(s >> 64);
    }
    // Constant-time final subtraction: out = t >= m ? t - m : t.
    std::vector<u64> d(n);
    u64 borrow = 0;
    for (usize j = 0; j < n; ++j) {
        const u128 s = u128(t[j]) - m[j] - borrow;
        d[j] = static_cast<u64>(s);
        borrow = static_cast<u64>(s >> 127);
    }
    const u64 use_sub = (t[n] != 0) | (borrow ^ 1);
    const u64 mask = ~use_sub + 1;  // all ones when subtracting
    for (usize j = 0; j < n; ++j) out[j] = (d[j] & mask) | (t[j] & ~mask);
}

Montgomery::Limbs Montgomery::to_mont(const BigNum& a) const {
    BigNum r = compare(a, m_) >= 0 ? mod(a, m_) : a;
    Limbs x = r.limbs;
    x.resize(n_, 0);
    Limbs out(n_);
    mont_mul(x.data(), r2_.data(), out.data());
    return out;
}

BigNum Montgomery::pow(const BigNum& base, const BigNum& exp, usize exp_bits) const {
    const usize n = n_;
    constexpr usize kWindow = 4, kTable = 1u << kWindow;
    std::vector<Limbs> table(kTable, Limbs(n));
    table[0] = one_;
    table[1] = to_mont(base);
    for (usize i = 2; i < kTable; ++i) mont_mul(table[i - 1].data(), table[1].data(), table[i].data());
    usize bits = std::max(exp_bits, exp.bit_length());
    bits = (bits + kWindow - 1) / kWindow * kWindow;
    Limbs acc = one_, tmp(n), sel(n);
    for (usize pos = bits; pos > 0; pos -= kWindow) {
        for (usize s = 0; s < kWindow; ++s) {
            mont_mul(acc.data(), acc.data(), tmp.data());
            acc.swap(tmp);
        }
        u64 w = 0;
        for (usize b = 0; b < kWindow; ++b) w |= u64(exp.bit(pos - 1 - b) ? 1 : 0) << (kWindow - 1 - b);
        std::fill(sel.begin(), sel.end(), 0);
        for (usize k = 0; k < kTable; ++k) {
            const u64 mask = ~((((u64(k) ^ w) - 1) >> 63) - 1);  // all ones iff k == w
            for (usize j = 0; j < n; ++j) sel[j] |= table[k][j] & mask;
        }
        mont_mul(acc.data(), sel.data(), tmp.data());
        acc.swap(tmp);
    }
    Limbs unit(n, 0);
    unit[0] = 1;
    mont_mul(acc.data(), unit.data(), tmp.data());
    BigNum r;
    r.limbs = tmp;
    trim(r);
    return r;
}

// -----------------------------------------------------------------------------
// Randomness and primes
// -----------------------------------------------------------------------------

void random_bytes(u8* out, usize size) {
    if (size == 0) return;
    if (CCRandomGenerateBytes(out, size) != kCCSuccess) std::abort();  // no entropy: never continue
}

BigNum random_bits(usize bits) {
    std::vector<u8> buf((bits + 7) / 8);
    random_bytes(buf.data(), buf.size());
    if (bits % 8) buf[0] &= static_cast<u8>((1u << (bits % 8)) - 1);
    return BigNum::from_be(buf);
}

BigNum random_range(const BigNum& lo, const BigNum& hi) {
    const BigNum span = sub(hi, lo);  // draw in [0, span] by rejection
    const usize bits = span.bit_length();
    for (;;) {
        BigNum r = random_bits(bits);
        if (compare(r, span) <= 0) return add(r, lo);
    }
}

bool is_probable_prime(const BigNum& n, int rounds) {
    if (n.bit_length() <= 1) return false;
    if (!n.is_odd()) return compare(n, BigNum::from_u64(2)) == 0;
    for (u32 p : small_primes()) {
        if (n.bit_length() <= 12 && compare(n, BigNum::from_u64(p)) == 0) return true;
        if (mod_u32(n, p) == 0) return false;
    }
    const BigNum n1 = sub_u64(n, 1);
    usize s = 0;
    while (!n1.bit(s)) ++s;
    BigNum d;
    {
        BigNum two_s;
        two_s.limbs.assign(s / 64 + 1, 0);
        two_s.limbs[s / 64] = u64(1) << (s % 64);
        divmod(n1, two_s, &d, nullptr);
    }
    const Montgomery mont(n);
    const BigNum two = BigNum::from_u64(2), n2 = sub_u64(n, 2), one = BigNum::from_u64(1);
    for (int r = 0; r < rounds; ++r) {
        const BigNum a = random_range(two, n2);
        BigNum x = mont.pow(a, d);
        if (compare(x, one) == 0 || compare(x, n1) == 0) continue;
        bool witness = true;
        for (usize i = 1; i < s; ++i) {
            x = mont.pow(x, two);
            if (compare(x, n1) == 0) {
                witness = false;
                break;
            }
        }
        if (witness) return false;
    }
    return true;
}

DsaGroup generate_dsa_group(usize p_bits, usize q_bits) {
    DsaGroup g;
    for (;;) {
        BigNum q = random_bits(q_bits);
        q.limbs.resize((q_bits + 63) / 64, 0);
        q.limbs[(q_bits - 1) / 64] |= u64(1) << ((q_bits - 1) % 64);
        q.limbs[0] |= 1;
        if (is_probable_prime(q, 40)) {
            g.q = q;
            break;
        }
    }
    const BigNum two_q = add(g.q, g.q);
    for (;;) {
        BigNum x = random_bits(p_bits);
        x.limbs.resize((p_bits + 63) / 64, 0);
        x.limbs[(p_bits - 1) / 64] |= u64(1) << ((p_bits - 1) % 64);
        BigNum c;
        divmod(x, two_q, nullptr, &c);
        BigNum p = add_u64(sub(x, c), 1);  // p = 2kq + 1
        if (p.bit_length() != p_bits) continue;
        bool sieved = false;
        for (u32 sp : small_primes()) {
            if (mod_u32(p, sp) == 0) {
                sieved = true;
                break;
            }
        }
        if (sieved || !is_probable_prime(p, 40)) continue;
        g.p = p;
        break;
    }
    BigNum e;
    divmod(sub_u64(g.p, 1), g.q, &e, nullptr);
    const Montgomery mont(g.p);
    for (u64 h = 2;; ++h) {
        BigNum gen = mont.pow(BigNum::from_u64(h), e);
        if (compare(gen, BigNum::from_u64(1)) != 0) {
            g.g = gen;
            break;
        }
    }
    return g;
}

} // namespace vitreo::winapi::bcrypt_bignum
