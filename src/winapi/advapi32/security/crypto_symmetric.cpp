// SPDX-License-Identifier: LGPL-2.1-only
/// @file crypto_symmetric.cpp
/// @brief The legacy CryptoAPI symmetric ciphers behind CryptEncrypt /
///        CryptDecrypt and the KP_* key parameters.
///
/// Contract: Learn (CryptEncrypt, CryptDecrypt, CryptSetKeyParam,
/// CryptGetKeyParam), RFC 2268 (RC2) and
/// tools/oracle_probe/advapi_safer/capi_keyparam_probe*.expected (Windows'
/// Strong provider; ciphertexts of SHA-1-derived keys reproduced bit for bit):
///  * block ciphers (RC2, DES, 3DES; 64-bit blocks) run CBC (default), ECB or
///    CFB with 8-bit feedback whatever KP_MODE_BITS says, from KP_IV (zero by
///    default); the final call adds PKCS#5 padding (decrypt checks and strips
///    it); a non-final call needs whole blocks and carries the chaining
///    register to the next call; after a final call the next message starts
///    from KP_IV again; setting KP_IV takes effect at once;
///  * RC4 keeps its keystream across non-final calls, KP_IV and KP_MODE do
///    not affect it;
///  * RC2 and RC4 key with the key material followed by KP_SALT; RC2's
///    effective key length (KP_EFFECTIVE_KEYLEN, default the key's 128 bits)
///    is RFC 2268's T1;
///  * KP_MODE CRYPT_MODE_OFB is accepted into the key but every block-cipher
///    call then fails ERROR_INTERNAL_ERROR (as Windows' provider does).

#include "winapi/advapi32/security/crypto_internal.hpp"

#include <CommonCrypto/CommonCryptor.h>

#include <array>
#include <cstring>

namespace vitreo::winapi::capi {

namespace {

constexpr u32 kCalgRc2 = 0x6602, kCalgRc4 = 0x6801, kCalgDes = 0x6601, kCalg3Des = 0x6603;
constexpr u32 CRYPT_MODE_CBC = 1, CRYPT_MODE_ECB = 2, CRYPT_MODE_OFB = 3, CRYPT_MODE_CFB = 4;
constexpr u32 NTE_BAD_DATA = 0x80090005u;
constexpr u32 ERROR_INTERNAL_ERROR = 1359;
constexpr usize kBlock = 8;

// RFC 2268 section 2: PITABLE.
constexpr std::array<u8, 256> kPiTable = {
    0xd9, 0x78, 0xf9, 0xc4, 0x19, 0xdd, 0xb5, 0xed, 0x28, 0xe9, 0xfd, 0x79, 0x4a, 0xa0, 0xd8, 0x9d,
    0xc6, 0x7e, 0x37, 0x83, 0x2b, 0x76, 0x53, 0x8e, 0x62, 0x4c, 0x64, 0x88, 0x44, 0x8b, 0xfb, 0xa2,
    0x17, 0x9a, 0x59, 0xf5, 0x87, 0xb3, 0x4f, 0x13, 0x61, 0x45, 0x6d, 0x8d, 0x09, 0x81, 0x7d, 0x32,
    0xbd, 0x8f, 0x40, 0xeb, 0x86, 0xb7, 0x7b, 0x0b, 0xf0, 0x95, 0x21, 0x22, 0x5c, 0x6b, 0x4e, 0x82,
    0x54, 0xd6, 0x65, 0x93, 0xce, 0x60, 0xb2, 0x1c, 0x73, 0x56, 0xc0, 0x14, 0xa7, 0x8c, 0xf1, 0xdc,
    0x12, 0x75, 0xca, 0x1f, 0x3b, 0xbe, 0xe4, 0xd1, 0x42, 0x3d, 0xd4, 0x30, 0xa3, 0x3c, 0xb6, 0x26,
    0x6f, 0xbf, 0x0e, 0xda, 0x46, 0x69, 0x07, 0x57, 0x27, 0xf2, 0x1d, 0x9b, 0xbc, 0x94, 0x43, 0x03,
    0xf8, 0x11, 0xc7, 0xf6, 0x90, 0xef, 0x3e, 0xe7, 0x06, 0xc3, 0xd5, 0x2f, 0xc8, 0x66, 0x1e, 0xd7,
    0x08, 0xe8, 0xea, 0xde, 0x80, 0x52, 0xee, 0xf7, 0x84, 0xaa, 0x72, 0xac, 0x35, 0x4d, 0x6a, 0x2a,
    0x96, 0x1a, 0xd2, 0x71, 0x5a, 0x15, 0x49, 0x74, 0x4b, 0x9f, 0xd0, 0x5e, 0x04, 0x18, 0xa4, 0xec,
    0xc2, 0xe0, 0x41, 0x6e, 0x0f, 0x51, 0xcb, 0xcc, 0x24, 0x91, 0xaf, 0x50, 0xa1, 0xf4, 0x70, 0x39,
    0x99, 0x7c, 0x3a, 0x85, 0x23, 0xb8, 0xb4, 0x7a, 0xfc, 0x02, 0x36, 0x5b, 0x25, 0x55, 0x97, 0x31,
    0x2d, 0x5d, 0xfa, 0x98, 0xe3, 0x8a, 0x92, 0xae, 0x05, 0xdf, 0x29, 0x10, 0x67, 0x6c, 0xba, 0xc9,
    0xd3, 0x00, 0xe6, 0xcf, 0xe1, 0x9e, 0xa8, 0x2c, 0x63, 0x16, 0x01, 0x3f, 0x58, 0xe2, 0x89, 0xa9,
    0x0d, 0x38, 0x34, 0x1b, 0xab, 0x33, 0xff, 0xb0, 0xbb, 0x48, 0x0c, 0x5f, 0xb9, 0xb1, 0xcd, 0x2e,
    0xc5, 0xf3, 0xdb, 0x47, 0xe5, 0xa5, 0x9c, 0x77, 0x0a, 0xa6, 0x20, 0x68, 0xfe, 0x7f, 0xc1, 0xad,
};

/// RFC 2268 key expansion: 64 16-bit words for key @p key and effective key
/// length @p bits (1..1024).
std::array<u16, 64> rc2_expand(const std::vector<u8>& key, u32 bits) {
    std::array<u8, 128> l{};
    const usize t = std::min<usize>(key.size(), 128);
    for (usize i = 0; i < t; ++i) l[i] = key[i];
    for (usize i = t; i < 128; ++i) l[i] = kPiTable[(l[i - 1] + l[i - t]) & 0xFF];
    const u32 t8 = (bits + 7) / 8;
    const u32 tm = 255u % (1u << (8 + bits - 8 * t8));
    l[128 - t8] = kPiTable[l[128 - t8] & tm];
    for (int i = 127 - static_cast<int>(t8); i >= 0; --i) l[i] = kPiTable[l[i + 1] ^ l[i + t8]];
    std::array<u16, 64> k{};
    for (usize i = 0; i < 64; ++i) k[i] = static_cast<u16>(l[2 * i] | (l[2 * i + 1] << 8));
    return k;
}

constexpr int kRc2Shift[4] = {1, 2, 3, 5};

void rc2_encrypt(const std::array<u16, 64>& k, u8* b) {
    u16 r[4];
    for (int i = 0; i < 4; ++i) r[i] = static_cast<u16>(b[2 * i] | (b[2 * i + 1] << 8));
    int j = 0;
    const auto mix = [&] {
        for (int i = 0; i < 4; ++i) {
            r[i] = static_cast<u16>(r[i] + k[j++] + (r[(i + 3) & 3] & r[(i + 2) & 3]) +
                                    (static_cast<u16>(~r[(i + 3) & 3]) & r[(i + 1) & 3]));
            r[i] = static_cast<u16>((r[i] << kRc2Shift[i]) | (r[i] >> (16 - kRc2Shift[i])));
        }
    };
    const auto mash = [&] {
        for (int i = 0; i < 4; ++i) r[i] = static_cast<u16>(r[i] + k[r[(i + 3) & 3] & 63]);
    };
    for (int n = 0; n < 5; ++n) mix();
    mash();
    for (int n = 0; n < 6; ++n) mix();
    mash();
    for (int n = 0; n < 5; ++n) mix();
    for (int i = 0; i < 4; ++i) {
        b[2 * i] = static_cast<u8>(r[i]);
        b[2 * i + 1] = static_cast<u8>(r[i] >> 8);
    }
}

void rc2_decrypt(const std::array<u16, 64>& k, u8* b) {
    u16 r[4];
    for (int i = 0; i < 4; ++i) r[i] = static_cast<u16>(b[2 * i] | (b[2 * i + 1] << 8));
    int j = 63;
    const auto rmix = [&] {
        for (int i = 3; i >= 0; --i) {
            r[i] = static_cast<u16>((r[i] >> kRc2Shift[i]) | (r[i] << (16 - kRc2Shift[i])));
            r[i] = static_cast<u16>(r[i] - k[j--] - (r[(i + 3) & 3] & r[(i + 2) & 3]) -
                                    (static_cast<u16>(~r[(i + 3) & 3]) & r[(i + 1) & 3]));
        }
    };
    const auto rmash = [&] {
        for (int i = 3; i >= 0; --i) r[i] = static_cast<u16>(r[i] - k[r[(i + 3) & 3] & 63]);
    };
    for (int n = 0; n < 5; ++n) rmix();
    rmash();
    for (int n = 0; n < 6; ++n) rmix();
    rmash();
    for (int n = 0; n < 5; ++n) rmix();
    for (int i = 0; i < 4; ++i) {
        b[2 * i] = static_cast<u8>(r[i]);
        b[2 * i + 1] = static_cast<u8>(r[i] >> 8);
    }
}

/// The key material the cipher is keyed with: the key, then the salt (RC2,
/// RC4).
std::vector<u8> cipher_key(const KeyCtx& key) {
    std::vector<u8> k = key.raw_key;
    if (key.alg_id == kCalgRc2 || key.alg_id == kCalgRc4) k.insert(k.end(), key.salt.begin(), key.salt.end());
    return k;
}

/// One raw 8-byte block through the key's cipher.
bool block(const KeyCtx& key, bool encrypt, u8* b) {
    if (key.alg_id == kCalgRc2) {
        const auto k = rc2_expand(cipher_key(key), key.effective_bits);
        if (encrypt) rc2_encrypt(k, b);
        else rc2_decrypt(k, b);
        return true;
    }
    const CCAlgorithm alg = key.alg_id == kCalgDes ? kCCAlgorithmDES : kCCAlgorithm3DES;
    u8 out[kBlock];
    usize moved = 0;
    const CCCryptorStatus st = CCCrypt(encrypt ? kCCEncrypt : kCCDecrypt, alg, kCCOptionECBMode,
                                       key.raw_key.data(), key.raw_key.size(), nullptr, b, kBlock, out, kBlock, &moved);
    if (st != kCCSuccess || moved != kBlock) return false;
    std::memcpy(b, out, kBlock);
    return true;
}

void rc4_init(KeyCtx& key) {
    const std::vector<u8> k = cipher_key(key);
    for (int i = 0; i < 256; ++i) key.rc4_s[i] = static_cast<u8>(i);
    u8 j = 0;
    for (int i = 0; i < 256 && !k.empty(); ++i) {
        j = static_cast<u8>(j + key.rc4_s[i] + k[i % k.size()]);
        std::swap(key.rc4_s[i], key.rc4_s[j]);
    }
    key.rc4_i = key.rc4_j = 0;
}

}  // namespace

bool capi_symmetric_alg(u32 alg_id) noexcept {
    return alg_id == kCalgRc2 || alg_id == kCalgRc4 || alg_id == kCalgDes || alg_id == kCalg3Des;
}

void capi_key_defaults(KeyCtx& key) {
    if (key.sym_ready) return;
    key.sym_ready = true;
    const bool is_block = key.alg_id != kCalgRc4;
    key.mode = is_block ? CRYPT_MODE_CBC : 0;
    key.padding = is_block ? 1u : 0u;  // PKCS5_PADDING
    key.mode_bits = 0;
    key.permissions = 0x3F;
    key.iv.assign(is_block ? kBlock : 0, 0);
    key.salt.clear();
    switch (key.alg_id) {
        case kCalgRc2: key.effective_bits = static_cast<u32>(key.raw_key.size() * 8); break;
        case kCalgDes: key.effective_bits = 56; break;
        case kCalg3Des: key.effective_bits = 168; break;
        default: key.effective_bits = 0; break;
    }
    capi_symmetric_reset(key);
}

void capi_symmetric_reset(KeyCtx& key) {
    key.stream_active = false;
    key.chain.clear();
    key.pending.clear();
}

u32 capi_symmetric_crypt(KeyCtx& key, bool encrypt, bool final, std::vector<u8>& data) {
    capi_key_defaults(key);
    if (key.alg_id == kCalgRc4) {
        if (!key.stream_active) {
            rc4_init(key);
            key.stream_active = true;
        }
        for (u8& b : data) {
            key.rc4_i = static_cast<u8>(key.rc4_i + 1);
            key.rc4_j = static_cast<u8>(key.rc4_j + key.rc4_s[key.rc4_i]);
            std::swap(key.rc4_s[key.rc4_i], key.rc4_s[key.rc4_j]);
            b ^= key.rc4_s[static_cast<u8>(key.rc4_s[key.rc4_i] + key.rc4_s[key.rc4_j])];
        }
        if (final) capi_symmetric_reset(key);
        return 0;
    }
    if (key.mode == CRYPT_MODE_OFB) return ERROR_INTERNAL_ERROR;
    if (!key.stream_active) {
        key.chain = key.iv;
        key.chain.resize(kBlock, 0);
        key.stream_active = true;
    }
    if (encrypt) {
        if (final) {
            const usize pad = kBlock - data.size() % kBlock;
            data.insert(data.end(), pad, static_cast<u8>(pad));
        } else if (data.size() % kBlock != 0) {
            return NTE_BAD_DATA;
        }
    } else if (data.size() % kBlock != 0) {
        return NTE_BAD_DATA;
    }
    for (usize at = 0; at < data.size(); at += kBlock) {
        u8* b = data.data() + at;
        switch (key.mode) {
            case CRYPT_MODE_ECB:
                if (!block(key, encrypt, b)) return NTE_BAD_DATA;
                break;
            case CRYPT_MODE_CFB:
                // 8-bit feedback: one byte per cipher call.
                for (usize n = 0; n < kBlock; ++n) {
                    u8 reg[kBlock];
                    std::memcpy(reg, key.chain.data(), kBlock);
                    if (!block(key, true, reg)) return NTE_BAD_DATA;
                    const u8 in = b[n];
                    b[n] = static_cast<u8>(in ^ reg[0]);
                    const u8 fed = encrypt ? b[n] : in;
                    std::memmove(key.chain.data(), key.chain.data() + 1, kBlock - 1);
                    key.chain[kBlock - 1] = fed;
                }
                break;
            default: {  // CBC
                if (encrypt) {
                    for (usize n = 0; n < kBlock; ++n) b[n] ^= key.chain[n];
                    if (!block(key, true, b)) return NTE_BAD_DATA;
                    std::memcpy(key.chain.data(), b, kBlock);
                } else {
                    u8 cipher[kBlock];
                    std::memcpy(cipher, b, kBlock);
                    if (!block(key, false, b)) return NTE_BAD_DATA;
                    for (usize n = 0; n < kBlock; ++n) b[n] ^= key.chain[n];
                    std::memcpy(key.chain.data(), cipher, kBlock);
                }
                break;
            }
        }
    }
    if (!encrypt && final) {
        if (data.empty()) {
            capi_symmetric_reset(key);
            return NTE_BAD_DATA;
        }
        const u8 pad = data.back();
        if (pad == 0 || pad > kBlock || pad > data.size()) {
            capi_symmetric_reset(key);
            return NTE_BAD_DATA;
        }
        for (usize n = data.size() - pad; n < data.size(); ++n) {
            if (data[n] != pad) {
                capi_symmetric_reset(key);
                return NTE_BAD_DATA;
            }
        }
        data.resize(data.size() - pad);
    }
    if (final) capi_symmetric_reset(key);
    return 0;
}

}  // namespace vitreo::winapi::capi
