// SPDX-License-Identifier: LGPL-2.1-only
/// @file bcrypt_digest.cpp
/// @brief Hash/HMAC primitives for the bcrypt KDFs. MD2..SHA512 come from
/// CommonCrypto; SHA-3 is FIPS 202 Keccak-f[1600] (CommonCrypto has none).

#include "bcrypt_digest.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstring>
#include <string_view>

namespace vitreo::winapi::bcrypt_digest {

namespace {
#include "ecc_contract.inc"

bool same(std::u16string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (a[i] != static_cast<unsigned char>(b[i])) return false;
    return true;
}

// ---- FIPS 202 SHA-3 -------------------------------------------------------
constexpr u64 kKeccakRc[24] = {
    0x0000000000000001ull, 0x0000000000008082ull, 0x800000000000808Aull, 0x8000000080008000ull,
    0x000000000000808Bull, 0x0000000080000001ull, 0x8000000080008081ull, 0x8000000000008009ull,
    0x000000000000008Aull, 0x0000000000000088ull, 0x0000000080008009ull, 0x000000008000000Aull,
    0x000000008000808Bull, 0x800000000000008Bull, 0x8000000000008089ull, 0x8000000000008003ull,
    0x8000000000008002ull, 0x8000000000000080ull, 0x000000000000800Aull, 0x800000008000000Aull,
    0x8000000080008081ull, 0x8000000000008080ull, 0x0000000080000001ull, 0x8000000080008008ull,
};
constexpr unsigned kKeccakRot[25] = {0,  1,  62, 28, 27, 36, 44, 6,  55, 20, 3,  10, 43,
                                     25, 39, 41, 45, 15, 21, 8,  18, 2,  61, 56, 14};

inline u64 rotl(u64 v, unsigned n) { return n == 0 ? v : (v << n) | (v >> (64 - n)); }

void keccak_f1600(u64 a[25]) {
    for (u64 rc : kKeccakRc) {
        u64 c[5], d[5], b[25];
        for (int x = 0; x < 5; ++x) c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
        for (int x = 0; x < 5; ++x) d[x] = c[(x + 4) % 5] ^ rotl(c[(x + 1) % 5], 1);
        for (int i = 0; i < 25; ++i) a[i] ^= d[i % 5];
        // rho + pi: B[y, 2x+3y] = rot(A[x, y], r[x, y])
        for (int x = 0; x < 5; ++x)
            for (int y = 0; y < 5; ++y)
                b[y + 5 * ((2 * x + 3 * y) % 5)] = rotl(a[x + 5 * y], kKeccakRot[x + 5 * y]);
        for (int x = 0; x < 5; ++x)
            for (int y = 0; y < 5; ++y)
                a[x + 5 * y] = b[x + 5 * y] ^ (~b[(x + 1) % 5 + 5 * y] & b[(x + 2) % 5 + 5 * y]);
        a[0] ^= rc;
    }
}

struct Sha3 {
    u64 a[25] = {};
    usize rate = 0, pos = 0, out = 0;
    void absorb_byte(u8 v) {
        a[pos / 8] ^= static_cast<u64>(v) << (8 * (pos % 8));
        if (++pos == rate) {
            keccak_f1600(a);
            pos = 0;
        }
    }
    void update(const u8* p, usize n) {
        for (usize i = 0; i < n; ++i) absorb_byte(p[i]);
    }
    std::vector<u8> finish() {
        // SHA-3 domain suffix 01 then pad10*1 (FIPS 202 sections 6.1, 5.1).
        a[pos / 8] ^= static_cast<u64>(0x06) << (8 * (pos % 8));
        a[(rate - 1) / 8] ^= static_cast<u64>(0x80) << (8 * ((rate - 1) % 8));
        keccak_f1600(a);
        std::vector<u8> r(out);
        for (usize i = 0; i < out; ++i) r[i] = static_cast<u8>(a[i / 8] >> (8 * (i % 8)));
        return r;
    }
};
} // namespace

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct Digest::State {
    CC_MD2_CTX md2;
    CC_MD4_CTX md4;
    CC_MD5_CTX md5;
    CC_SHA1_CTX sha1;
    CC_SHA256_CTX sha256;
    CC_SHA512_CTX sha512; // also SHA-384
    Sha3 sha3;
};

std::optional<DigestId> digest_from_cng_name(std::u16string_view n) {
    if (same(n, BCRYPT_MD2_ALGORITHM_W)) return DigestId::MD2;
    if (same(n, BCRYPT_MD4_ALGORITHM_W)) return DigestId::MD4;
    if (same(n, BCRYPT_MD5_ALGORITHM_W)) return DigestId::MD5;
    if (same(n, BCRYPT_SHA1_ALGORITHM_W)) return DigestId::SHA1;
    if (same(n, BCRYPT_SHA256_ALGORITHM_W)) return DigestId::SHA256;
    if (same(n, BCRYPT_SHA384_ALGORITHM_W)) return DigestId::SHA384;
    if (same(n, BCRYPT_SHA512_ALGORITHM_W)) return DigestId::SHA512;
    if (same(n, BCRYPT_SHA3_256_ALGORITHM_W)) return DigestId::SHA3_256;
    if (same(n, BCRYPT_SHA3_384_ALGORITHM_W)) return DigestId::SHA3_384;
    if (same(n, BCRYPT_SHA3_512_ALGORITHM_W)) return DigestId::SHA3_512;
    return std::nullopt;
}

usize digest_size(DigestId id) {
    switch (id) {
    case DigestId::MD2: case DigestId::MD4: case DigestId::MD5: return 16;
    case DigestId::SHA1: return 20;
    case DigestId::SHA256: case DigestId::SHA3_256: return 32;
    case DigestId::SHA384: case DigestId::SHA3_384: return 48;
    case DigestId::SHA512: case DigestId::SHA3_512: return 64;
    }
    return 0;
}

usize digest_block_size(DigestId id) {
    switch (id) {
    case DigestId::MD2: return 16;
    case DigestId::MD4: case DigestId::MD5: case DigestId::SHA1: case DigestId::SHA256: return 64;
    case DigestId::SHA384: case DigestId::SHA512: return 128;
    case DigestId::SHA3_256: return 136;
    case DigestId::SHA3_384: return 104;
    case DigestId::SHA3_512: return 72;
    }
    return 0;
}

Digest::Digest(DigestId id) : id_(id), state_(new State{}) {
    switch (id) {
    case DigestId::MD2: CC_MD2_Init(&state_->md2); break;
    case DigestId::MD4: CC_MD4_Init(&state_->md4); break;
    case DigestId::MD5: CC_MD5_Init(&state_->md5); break;
    case DigestId::SHA1: CC_SHA1_Init(&state_->sha1); break;
    case DigestId::SHA256: CC_SHA256_Init(&state_->sha256); break;
    case DigestId::SHA384: CC_SHA384_Init(&state_->sha512); break;
    case DigestId::SHA512: CC_SHA512_Init(&state_->sha512); break;
    case DigestId::SHA3_256: case DigestId::SHA3_384: case DigestId::SHA3_512:
        state_->sha3.out = digest_size(id);
        state_->sha3.rate = digest_block_size(id);
        break;
    }
}

Digest::~Digest() { delete state_; }

void Digest::update(const u8* p, usize n) {
    // CC_* take CC_LONG lengths; feed in bounded chunks.
    while (n != 0) {
        const auto chunk = static_cast<CC_LONG>(n > 0x40000000u ? 0x40000000u : n);
        switch (id_) {
        case DigestId::MD2: CC_MD2_Update(&state_->md2, p, chunk); break;
        case DigestId::MD4: CC_MD4_Update(&state_->md4, p, chunk); break;
        case DigestId::MD5: CC_MD5_Update(&state_->md5, p, chunk); break;
        case DigestId::SHA1: CC_SHA1_Update(&state_->sha1, p, chunk); break;
        case DigestId::SHA256: CC_SHA256_Update(&state_->sha256, p, chunk); break;
        case DigestId::SHA384: CC_SHA384_Update(&state_->sha512, p, chunk); break;
        case DigestId::SHA512: CC_SHA512_Update(&state_->sha512, p, chunk); break;
        case DigestId::SHA3_256: case DigestId::SHA3_384: case DigestId::SHA3_512:
            state_->sha3.update(p, chunk);
            break;
        }
        p += chunk;
        n -= chunk;
    }
}

std::vector<u8> Digest::finish() {
    std::vector<u8> out(digest_size(id_));
    switch (id_) {
    case DigestId::MD2: CC_MD2_Final(out.data(), &state_->md2); break;
    case DigestId::MD4: CC_MD4_Final(out.data(), &state_->md4); break;
    case DigestId::MD5: CC_MD5_Final(out.data(), &state_->md5); break;
    case DigestId::SHA1: CC_SHA1_Final(out.data(), &state_->sha1); break;
    case DigestId::SHA256: CC_SHA256_Final(out.data(), &state_->sha256); break;
    case DigestId::SHA384: CC_SHA384_Final(out.data(), &state_->sha512); break;
    case DigestId::SHA512: CC_SHA512_Final(out.data(), &state_->sha512); break;
    case DigestId::SHA3_256: case DigestId::SHA3_384: case DigestId::SHA3_512:
        out = state_->sha3.finish();
        break;
    }
    return out;
}

#pragma clang diagnostic pop

std::vector<u8> hash(DigestId id, const std::vector<u8>& data) {
    Digest d(id);
    d.update(data);
    return d.finish();
}

Hmac::Hmac(DigestId id, const u8* key, usize key_size) : id_(id), inner_(id) {
    const usize block = digest_block_size(id);
    std::vector<u8> k(key, key + key_size);
    if (k.size() > block) k = hash(id, k);
    k.resize(block, 0);
    std::vector<u8> ipad(block);
    opad_key_.resize(block);
    for (usize i = 0; i < block; ++i) {
        ipad[i] = static_cast<u8>(k[i] ^ 0x36);
        opad_key_[i] = static_cast<u8>(k[i] ^ 0x5c);
    }
    inner_.update(ipad);
}

std::vector<u8> Hmac::finish() {
    const std::vector<u8> inner = inner_.finish();
    Digest outer(id_);
    outer.update(opad_key_);
    outer.update(inner);
    return outer.finish();
}

std::vector<u8> hmac(DigestId id, const std::vector<u8>& key, const std::vector<u8>& data) {
    Hmac h(id, key.data(), key.size());
    h.update(data);
    return h.finish();
}

} // namespace vitreo::winapi::bcrypt_digest
