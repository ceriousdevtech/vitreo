// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypto_cipher_exports.cpp
/// @brief advapi32 legacy CryptoAPI ciphers: CryptEncrypt, CryptDecrypt,
/// CryptDeriveKey, CryptGetKeyParam, CryptSetKeyParam, CryptGenRandom and
/// SystemFunction036.
///
/// Part of the legacy CryptoAPI shim; the other slices live in the
/// crypto_*_exports.cpp files and share crypto_internal.hpp.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "winapi/advapi32/security/crypto_internal.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <array>
#include <cstring>
#include <mutex>
#include <stdlib.h> // arc4random_buf
#include <utility>
#include <variant>
#include <vector>
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>

namespace vitreo::winapi::inline advapi32 {

using namespace capi;

namespace {

// ---------------------------------------------------------------------------
// CryptoAPI symmetric key derivation and bulk encryption.
//
// Measured against real Windows rather than assumed. For the Base provider,
// PROV_RSA_FULL: RC4 and RC2 derive 128-bit keys, DES 64-bit, 3DES 192-bit,
// and AES is not offered at all (CryptDeriveKey returns NTE_BAD_ALGID). Block
// ciphers run CBC with a zero IV and PKCS#5 padding, which is why 16 bytes of
// plaintext encrypt to 24.
//
// The derivation itself: when the required key is no longer than the hash, the
// key is simply the leading bytes of the digest. Verified bit-for-bit --
// RC4 over SHA-1("vitrum-probe-password") reproduces Windows' exact ciphertext
// c81c3df60c2aad98c1e8e752aa4e7103.
// ---------------------------------------------------------------------------

constexpr u32 kCalgRc2  = 0x00006602;
constexpr u32 kCalgRc4  = 0x00006801;
constexpr u32 kCalgDes  = 0x00006601;
constexpr u32 kCalg3Des = 0x00006603;

/// Key length in bytes for the Base provider, or 0 when unsupported.
[[nodiscard]] u32 crypt_alg_key_bytes(u32 alg_id) noexcept {
    switch (alg_id) {
        case kCalgRc4:  return 16;   // 128 bits
        case kCalgRc2:  return 16;   // 128 bits
        case kCalgDes:  return 8;    // 64 bits
        case kCalg3Des: return 24;   // 192 bits
        default:        return 0;
    }
}

/// Cipher block size in bytes; 0 marks a stream cipher.
[[nodiscard]] u32 crypt_alg_block_bytes(u32 alg_id) noexcept {
    return alg_id == kCalgRc4 ? 0u : 8u;
}

/// Derive @p want bytes of key material from a finished digest.
///
/// The short case is the leading bytes. The long case is the documented
/// expansion: two 64-byte buffers filled with 0x36 / 0x5C, XORed with the
/// hash, hashed again, and concatenated.
[[nodiscard]] std::vector<u8> crypt_derive_material(
        const std::vector<u8>& digest, u32 want, u32 hash_alg) {
    if (want <= digest.size()) {
        return std::vector<u8>(digest.begin(), digest.begin() + want);
    }
    std::array<u8, 64> b1{}, b2{};
    b1.fill(0x36);
    b2.fill(0x5C);
    for (usize i = 0; i < digest.size() && i < 64; ++i) {
        b1[i] = static_cast<u8>(b1[i] ^ digest[i]);
        b2[i] = static_cast<u8>(b2[i] ^ digest[i]);
    }
    std::vector<u8> out;
    const bool md5 = (hash_alg == 0x00008003u);
    if (md5) {
        std::array<u8, CC_MD5_DIGEST_LENGTH> h1{}, h2{};
        CC_MD5(b1.data(), 64, h1.data());
        CC_MD5(b2.data(), 64, h2.data());
        out.insert(out.end(), h1.begin(), h1.end());
        out.insert(out.end(), h2.begin(), h2.end());
    } else {
        std::array<u8, CC_SHA1_DIGEST_LENGTH> h1{}, h2{};
        CC_SHA1(b1.data(), 64, h1.data());
        CC_SHA1(b2.data(), 64, h2.data());
        out.insert(out.end(), h1.begin(), h1.end());
        out.insert(out.end(), h2.begin(), h2.end());
    }
    out.resize(want);
    return out;
}

} // namespace

namespace {

// CryptEncrypt / CryptDecrypt / CryptDeriveKey -- register with correct
// stdcall so a missing-export stub cannot smash the x86 stack.
// Symmetric derive/encrypt is not implemented yet; fail.
// BOOL CryptEncrypt(HCRYPTKEY, HCRYPTHASH, BOOL Final, DWORD,
//                   BYTE* pbData, DWORD* pdwDataLen, DWORD dwBufLen)
void advapi32_CryptEncrypt(Marshaler& m, CryptState& state) {
    CryptState* s_state = &state;
    constexpr u32 NTE_BAD_KEY = 0x80090003u;
    constexpr u32 NTE_BAD_LEN = 0x80090004u;
    const u32 h_key = static_cast<u32>(m.arg(0));
    const bool final_block = m.arg(2) != 0;
    const GuestAddr data = m.arg_ptr(4);
    const GuestAddr len_ptr = m.arg_ptr(5);
    const u32 buf_len = static_cast<u32>(m.arg(6));

    std::lock_guard<std::mutex> lock(s_state->mtx);
    auto it = s_state->keys.find(h_key);
    if (it == s_state->keys.end() || it->second.raw_key.empty() || !capi_symmetric_alg(it->second.alg_id)) {
        set_last_error(it == s_state->keys.end() ? error_codes::ERROR_INVALID_PARAMETER : NTE_BAD_KEY);
        m.set_return(0);
        return;
    }
    KeyCtx& key = it->second;
    capi_key_defaults(key);
    const u32 in_len = len_ptr ? m.read_u32(len_ptr).value_or(0) : 0;
    const bool block = key.alg_id != 0x6801u;
    const u32 out_len = block && final_block ? in_len + (8u - in_len % 8u) : in_len;
    // A NULL data pointer is the size query: report the padded length
    // without touching the running cipher.
    if (data == 0) {
        if (len_ptr) (void)m.write_u32(len_ptr, out_len);
        m.set_return(1);
        return;
    }
    if (out_len > buf_len) {
        if (len_ptr) (void)m.write_u32(len_ptr, out_len);
        set_last_error(NTE_BAD_LEN);
        m.set_return(0);
        return;
    }
    std::vector<u8> buf(in_len);
    if (in_len && m.memory().read_bytes(data, reinterpret_cast<Byte*>(buf.data()), in_len).is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (const u32 error = capi_symmetric_crypt(key, true, final_block, buf); error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    (void)m.memory().write_bytes(data, reinterpret_cast<const Byte*>(buf.data()), buf.size());
    if (len_ptr) (void)m.write_u32(len_ptr, static_cast<u32>(buf.size()));
    VITREO_TRACE("[advapi32] CryptEncrypt(key=0x%x) %u -> %zu bytes\n", h_key, in_len, buf.size());
    m.set_return(1);
}

// BOOL CryptDecrypt(HCRYPTKEY, HCRYPTHASH, BOOL Final, DWORD,
//                   BYTE* pbData, DWORD* pdwDataLen)
void advapi32_CryptDecrypt(Marshaler& m, CryptState& state) {
    CryptState* s_state = &state;
    constexpr u32 NTE_BAD_KEY = 0x80090003u;
    const u32 h_key = static_cast<u32>(m.arg(0));
    const bool final_block = m.arg(2) != 0;
    const GuestAddr data = m.arg_ptr(4);
    const GuestAddr len_ptr = m.arg_ptr(5);

    std::lock_guard<std::mutex> lock(s_state->mtx);
    auto it = s_state->keys.find(h_key);
    if (it == s_state->keys.end() || it->second.raw_key.empty() || !capi_symmetric_alg(it->second.alg_id)) {
        set_last_error(NTE_BAD_KEY);
        m.set_return(0);
        return;
    }
    const u32 in_len = len_ptr ? m.read_u32(len_ptr).value_or(0) : 0;
    std::vector<u8> buf(in_len);
    if (in_len && m.memory().read_bytes(data, reinterpret_cast<Byte*>(buf.data()), in_len).is_err()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (const u32 error = capi_symmetric_crypt(it->second, false, final_block, buf); error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    (void)m.memory().write_bytes(data, reinterpret_cast<const Byte*>(buf.data()), buf.size());
    if (len_ptr) (void)m.write_u32(len_ptr, static_cast<u32>(buf.size()));
    VITREO_TRACE("[advapi32] CryptDecrypt(key=0x%x) %u -> %zu bytes\n", h_key, in_len, buf.size());
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

// CryptDeriveKey(HCRYPTPROV, ALG_ID, HCRYPTHASH, DWORD, HCRYPTKEY*)
// -- 5 args, stdcall=20. Learn: session-key derivation from a hash.
void advapi32_CryptDeriveKey(Marshaler& m, CryptState& state) {
    CryptState* s_state = &state;
    constexpr u32 NTE_BAD_ALGID = 0x80090008u;
    constexpr u32 NTE_BAD_HASH  = 0x80090002u;
    const u32 provider = static_cast<u32>(m.arg(0));
    const u32 alg_id   = static_cast<u32>(m.arg(1));
    const u32 h_hash   = static_cast<u32>(m.arg(2));
    const u32 flags    = static_cast<u32>(m.arg(3));
    const GuestAddr out_key = m.arg_ptr(4);

    // A NULL hash handle is rejected before the algorithm is even
    // looked at: Windows returns ERROR_INVALID_PARAMETER for
    // hash=0 with a good algid, a bad algid, and a NULL provider
    // alike. Checking the algid first would report NTE_BAD_ALGID
    // for a case Windows calls a plain parameter error.
    if (h_hash == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    const u32 want = crypt_alg_key_bytes(alg_id);
    if (want == 0) {
        // AES is genuinely absent from the Base provider on
        // Windows too -- verified, so this is the real answer.
        VITREO_TRACE("[advapi32] CryptDeriveKey alg=0x%x -> NTE_BAD_ALGID\n", alg_id);
        set_last_error(NTE_BAD_ALGID);
        m.set_return(0);
        return;
    }
    if (out_key == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    std::lock_guard<std::mutex> lock(s_state->mtx);
    auto it = s_state->hashes.find(h_hash);
    if (it == s_state->hashes.end()) {
        set_last_error(NTE_BAD_HASH);
        m.set_return(0);
        return;
    }
    auto& hc = it->second;
    u32 digest_len = 0;
    switch (hc.alg_id) {
        case 0x00008003: digest_len = CC_MD5_DIGEST_LENGTH; break;
        case 0x00008004: digest_len = CC_SHA1_DIGEST_LENGTH; break;
        case 0x0000800c: digest_len = CC_SHA256_DIGEST_LENGTH; break;
        case 0x0000800e: digest_len = CC_SHA512_DIGEST_LENGTH; break;
        default: break;
    }
    if (digest_len == 0) {
        set_last_error(NTE_BAD_HASH);
        m.set_return(0);
        return;
    }
    // Deriving finalises the hash, exactly as HP_HASHVAL does.
    if (hc.finished_digest.empty()) {
        hc.finished_digest.resize(digest_len);
        if (auto* c = std::get_if<CC_MD5_CTX>(&hc.ctx)) {
            CC_MD5_Final(hc.finished_digest.data(), c);
        } else if (auto* c = std::get_if<CC_SHA1_CTX>(&hc.ctx)) {
            CC_SHA1_Final(hc.finished_digest.data(), c);
        } else if (auto* c = std::get_if<CC_SHA256_CTX>(&hc.ctx)) {
            CC_SHA256_Final(hc.finished_digest.data(), c);
        } else if (auto* c = std::get_if<CC_SHA512_CTX>(&hc.ctx)) {
            CC_SHA512_Final(hc.finished_digest.data(), c);
        }
    }

    KeyCtx kc;
    kc.provider = provider;
    kc.alg_id = alg_id;
    kc.exportable = (flags & 0x00000001u) != 0;  // CRYPT_EXPORTABLE
    kc.raw_key = crypt_derive_material(hc.finished_digest, want,
                                       hc.alg_id);
    const u32 handle = s_state->next_key++;
    s_state->keys.emplace(handle, std::move(kc));
    (void)m.write_u32(out_key, handle);
    VITREO_TRACE("[advapi32] CryptDeriveKey(alg=0x%x) -> key=0x%x (%u bytes)\n",
                 alg_id, handle, want);
    m.set_return(1);
}

// BOOL CryptGetKeyParam(HCRYPTKEY, DWORD dwParam, BYTE* pbData,
//                       DWORD* pdwDataLen, DWORD dwFlags)
//   -- 5 args, stdcall=20.
//
// Was not registered at all, so it reached the generic missing-export
// stub: that returns a TRUE-shaped 0xFFFFFFFF *and pops 0 stdcall
// bytes*, so every caller both believed a bogus value and lost 20
// bytes of stack. Values verified against Windows' Base provider.
void advapi32_CryptGetKeyParam(Marshaler& m, CryptState& state) {
    CryptState* s_state = &state;
    constexpr u32 KP_IV = 1, KP_SALT = 2, KP_PADDING = 3, KP_MODE = 4, KP_MODE_BITS = 5, KP_PERMISSIONS = 6,
                  KP_ALGID = 7, KP_BLOCKLEN = 8, KP_KEYLEN = 9, KP_EFFECTIVE_KEYLEN = 19;
    constexpr u32 NTE_BAD_KEY  = 0x80090003u;
    constexpr u32 NTE_BAD_TYPE = 0x8009000Au;
    constexpr u32 NTE_BAD_FLAGS = 0x80090009u;
    constexpr u32 NTE_BAD_KEY_STATE = 0x80090011u;
    const u32 h_key = static_cast<u32>(m.arg(0));
    const u32 param = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    const GuestAddr len_ptr = m.arg_ptr(3);
    const u32 flags = static_cast<u32>(m.arg(4));

    std::lock_guard<std::mutex> lock(s_state->mtx);
    auto it = s_state->keys.find(h_key);
    if (it == s_state->keys.end()) {
        set_last_error(NTE_BAD_KEY);
        m.set_return(0);
        return;
    }
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };
    if (flags != 0) return fail(NTE_BAD_FLAGS);
    KeyCtx& key = it->second;
    const bool symmetric = capi_symmetric_alg(key.alg_id) && !key.raw_key.empty();
    const bool rsa = !key.modulus_be.empty();
    if (symmetric) capi_key_defaults(key);
    std::vector<u8> value;
    const auto dword = [&](u32 v) { value.resize(4); std::memcpy(value.data(), &v, 4); };
    const u32 alg = key.alg_id;
    switch (param) {
        case KP_ALGID: dword(alg); break;
        case KP_KEYLEN:
            if (rsa) dword(static_cast<u32>(key.modulus_be.size() * 8));
            else dword(static_cast<u32>(key.raw_key.empty() ? crypt_alg_key_bytes(alg) * 8u : key.raw_key.size() * 8));
            break;
        case KP_BLOCKLEN:
            if (rsa) dword(static_cast<u32>(key.modulus_be.size() * 8));
            else dword(crypt_alg_block_bytes(alg) * 8u);
            break;
        case KP_MODE: dword(symmetric ? key.mode : 0); break;
        case KP_MODE_BITS: dword(symmetric ? key.mode_bits : 0); break;
        case KP_PADDING: dword(symmetric ? key.padding : 0); break;
        case KP_PERMISSIONS: dword(key.permissions); break;
        case KP_IV: if (symmetric) value = key.iv; break;
        case KP_SALT:
            if (rsa) return fail(NTE_BAD_KEY_STATE);
            if (symmetric) value = key.salt;
            break;
        case KP_EFFECTIVE_KEYLEN:
            if (!symmetric || alg == 0x6801u) return fail(NTE_BAD_KEY);
            dword(key.effective_bits);
            break;
        default:
            return fail(NTE_BAD_TYPE);
    }
    const u32 need = static_cast<u32>(value.size());
    const u32 cb = len_ptr ? m.read_u32(len_ptr).value_or(0) : 0;
    if (len_ptr) (void)m.write_u32(len_ptr, need);
    if (out == 0) {
        m.set_return(1);
        return;
    }
    if (cb < need) return fail(error_codes::ERROR_MORE_DATA);
    if (need) (void)m.memory().write_bytes(out, reinterpret_cast<const Byte*>(value.data()), need);
    m.set_return(1);
}

// BOOL CryptSetKeyParam(HCRYPTKEY, DWORD dwParam, const BYTE* pbData,
//                       DWORD dwFlags) -- 16.
// Learn CryptSetKeyParam; tools/oracle_probe/advapi_safer/
// capi_keyparam_probe*.expected (the Strong provider, x86 = x64):
//  - a key handle that is not live -> ERROR_INVALID_PARAMETER; dwFlags other
//    than 0 -> NTE_BAD_FLAGS; NULL pbData -> ERROR_INVALID_PARAMETER (RC4's
//    KP_IV takes NULL);
//  - KP_IV: the block cipher's next message starts from it (stream ciphers
//    accept and ignore it); KP_MODE: CBC, ECB, CFB; OFB is stored and fails
//    ERROR_INTERNAL_ERROR; anything else NTE_BAD_DATA; KP_MODE_BITS 1..64 else
//    NTE_BAD_DATA; KP_PADDING PKCS5_PADDING only, else NTE_BAD_DATA;
//    KP_PERMISSIONS: bits outside CRYPT_ENCRYPT..CRYPT_ARCHIVE NTE_BAD_FLAGS,
//    CRYPT_EXPORT is kept from the key; KP_EFFECTIVE_KEYLEN: RC2 only (others
//    NTE_BAD_KEY), 1..1024 else NTE_BAD_DATA; KP_SALT (11 bytes) and
//    KP_SALT_EX (a CRYPT_DATA_BLOB): RC2 and RC4 only, else NTE_BAD_KEY;
//  - RSA keys: KP_PERMISSIONS as above, KP_IV and KP_PADDING accepted and
//    ignored, KP_MODE NTE_BAD_KEY;
//  - KP_HIGHEST_VERSION, KP_OAEP_PARAMS (SChannel / RSA OAEP keys only) ->
//    NTE_BAD_KEY; every other parameter -> NTE_BAD_TYPE.
void advapi32_CryptSetKeyParam(Marshaler& m, CryptState& state) {
    constexpr u32 KP_IV = 1, KP_SALT = 2, KP_PADDING = 3, KP_MODE = 4, KP_MODE_BITS = 5, KP_PERMISSIONS = 6,
                  KP_SALT_EX = 10, KP_EFFECTIVE_KEYLEN = 19, KP_OAEP_PARAMS = 36, KP_HIGHEST_VERSION = 41;
    constexpr u32 NTE_BAD_KEY = 0x80090003u, NTE_BAD_DATA = 0x80090005u, NTE_BAD_FLAGS = 0x80090009u,
                  NTE_BAD_TYPE = 0x8009000Au;
    constexpr u32 ERROR_INTERNAL_ERROR = 1359;
    constexpr u32 CRYPT_EXPORT = 0x4, kPermissionBits = 0x1FF;
    const u32 h_key = static_cast<u32>(m.arg(0));
    const u32 param = static_cast<u32>(m.arg(1));
    const GuestAddr data = m.arg_ptr(2);
    const u32 flags = static_cast<u32>(m.arg(3));
    const auto fail = [&](u32 e) { set_last_error(e); m.set_return(0); };

    std::lock_guard<std::mutex> lock(state.mtx);
    auto it = state.keys.find(h_key);
    if (it == state.keys.end()) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (flags != 0) return fail(NTE_BAD_FLAGS);
    KeyCtx& key = it->second;
    const bool symmetric = capi_symmetric_alg(key.alg_id) && !key.raw_key.empty();
    const bool stream = key.alg_id == 0x6801u;
    if (symmetric) capi_key_defaults(key);
    const auto read_u32 = [&](u32& v) { return data != 0 && m.read_u32(data).is_ok() && (v = m.read_u32(data).value(), true); };
    u32 v = 0;
    switch (param) {
        case KP_IV: {
            if (data == 0) {
                if (symmetric && stream) break;
                return fail(error_codes::ERROR_INVALID_PARAMETER);
            }
            if (!symmetric || stream) break;
            std::vector<u8> iv(8);
            if (m.memory().read_bytes(data, reinterpret_cast<Byte*>(iv.data()), iv.size()).is_err())
                return fail(error_codes::ERROR_INVALID_PARAMETER);
            key.iv = std::move(iv);
            // Takes effect at once, mid-message included (measured).
            if (key.stream_active) key.chain = key.iv;
            break;
        }
        case KP_MODE:
            if (!symmetric) return fail(NTE_BAD_KEY);
            if (!read_u32(v)) return fail(error_codes::ERROR_INVALID_PARAMETER);
            if (v < 1 || v > 4) return fail(NTE_BAD_DATA);
            key.mode = v;  // RC4 stores it too, without effect (measured)
            if (v == 3 && !stream) {
                capi_symmetric_reset(key);
                return fail(ERROR_INTERNAL_ERROR);
            }
            capi_symmetric_reset(key);
            break;
        case KP_MODE_BITS:
            if (!read_u32(v)) return fail(error_codes::ERROR_INVALID_PARAMETER);
            if (v < 1 || v > 64) return fail(NTE_BAD_DATA);
            if (symmetric) key.mode_bits = v;
            break;
        case KP_PADDING:
            if (!read_u32(v)) return fail(error_codes::ERROR_INVALID_PARAMETER);
            if (v != 1) return fail(NTE_BAD_DATA);
            if (symmetric && !stream) key.padding = v;  // RC4 keeps 0 (measured)
            break;
        case KP_PERMISSIONS:
            if (!read_u32(v)) return fail(error_codes::ERROR_INVALID_PARAMETER);
            if ((v & ~kPermissionBits) != 0) return fail(NTE_BAD_FLAGS);
            key.permissions = (v & ~CRYPT_EXPORT) | (key.permissions & CRYPT_EXPORT);
            break;
        case KP_EFFECTIVE_KEYLEN:
            if (!symmetric || key.alg_id != 0x6602u) return fail(NTE_BAD_KEY);
            if (!read_u32(v)) return fail(error_codes::ERROR_INVALID_PARAMETER);
            if (v < 1 || v > 1024) return fail(NTE_BAD_DATA);
            key.effective_bits = v;
            capi_symmetric_reset(key);
            break;
        case KP_SALT:
        case KP_SALT_EX: {
            if (!symmetric || (key.alg_id != 0x6602u && key.alg_id != 0x6801u)) return fail(NTE_BAD_KEY);
            if (data == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
            std::vector<u8> salt;
            if (param == KP_SALT) {
                salt.resize(11);
                if (m.memory().read_bytes(data, reinterpret_cast<Byte*>(salt.data()), salt.size()).is_err())
                    return fail(error_codes::ERROR_INVALID_PARAMETER);
            } else {
                // CRYPT_DATA_BLOB { DWORD cbData; BYTE* pbData; }
                const u32 cb = m.read_u32(data).value_or(0);
                const GuestAddr p = m.cpu_is_64bit() ? static_cast<GuestAddr>(m.read_u64(data + 8).value_or(0))
                                                     : static_cast<GuestAddr>(m.read_u32(data + 4).value_or(0));
                salt.resize(cb);
                if (cb != 0 && (p == 0 || m.memory().read_bytes(p, reinterpret_cast<Byte*>(salt.data()), cb).is_err()))
                    return fail(error_codes::ERROR_INVALID_PARAMETER);
            }
            key.salt = std::move(salt);
            capi_symmetric_reset(key);
            break;
        }
        case KP_OAEP_PARAMS:
        case KP_HIGHEST_VERSION:
            return fail(NTE_BAD_KEY);
        default:
            return fail(NTE_BAD_TYPE);
    }
    m.set_return(1);
}

// CryptGenRandom(HCRYPTPROV, DWORD, BYTE*) -- 3 args, stdcall=12
void advapi32_CryptGenRandom(Marshaler& m, CryptState& state) {
    CryptState* s_state = &state;
    constexpr u32 NTE_BAD_UID = 0x80090001u;
    const u32 provider = static_cast<u32>(m.arg(0));
    const u32 cb = static_cast<u32>(m.arg(1));
    const GuestAddr buf = m.arg_ptr(2);
    {
        std::lock_guard<std::mutex> lock(s_state->mtx);
        if (!s_state->providers.contains(provider)) {
            VITREO_TRACE(
                "[advapi32] CryptGenRandom(hprov=0x%x, cb=%u, "
                "buf=0x%llx) -> FALSE NTE_BAD_UID\n",
                provider, cb,
                static_cast<unsigned long long>(buf));
            set_last_error(NTE_BAD_UID);
            m.set_return(0);
            return;
        }
    }
    if (cb == 0) {
        VITREO_TRACE(
            "[advapi32] CryptGenRandom(hprov=0x%x, cb=0, "
            "buf=0x%llx) -> TRUE\n",
            provider, static_cast<unsigned long long>(buf));
        m.set_return(1); return;
    }
    if (buf == 0) {
        VITREO_TRACE(
            "[advapi32] CryptGenRandom(hprov=0x%x, cb=%u, "
            "buf=NULL) -> FALSE ERROR_INVALID_PARAMETER\n",
            provider, cb);
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0); return;
    }
    std::vector<u8> rnd(cb);
    arc4random_buf(rnd.data(), cb);
    if (m.memory().write_bytes(
            buf, reinterpret_cast<const Byte*>(rnd.data()), cb)
            .is_err()) {
        VITREO_TRACE(
            "[advapi32] CryptGenRandom(hprov=0x%x, cb=%u, "
            "buf=0x%llx) -> FALSE ERROR_NOACCESS\n",
            provider, cb,
            static_cast<unsigned long long>(buf));
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    VITREO_TRACE(
        "[advapi32] CryptGenRandom(hprov=0x%x, cb=%u, "
        "buf=0x%llx) -> TRUE\n",
        provider, cb, static_cast<unsigned long long>(buf));
    m.set_return(1);
}

// SystemFunction036 (RtlGenRandom alias) -- 2 args, stdcall=8
// BOOLEAN RtlGenRandom(PVOID buf, ULONG len)
void advapi32_SystemFunction036(Marshaler& m) {
    GuestAddr buf = m.arg_ptr(0);
    u32 cb = static_cast<u32>(m.arg(1));
    if (cb == 0) { m.set_return(1); return; }
    if (buf == 0) { m.set_return(0); return; }
    std::vector<u8> rnd(cb);
    arc4random_buf(rnd.data(), cb);
    Byte* host = m.memory().host_ptr_mut(buf, cb);
    if (host) std::memcpy(host, rnd.data(), cb);
    else (void)m.memory().write_bytes(buf,
        reinterpret_cast<const Byte*>(rnd.data()), cb);
    m.set_return(1);
}

constexpr ExportRow<CryptState> kCryptoCipherExports[] = {
    row<CryptState, advapi32_CryptEncrypt>("CryptEncrypt", 0, 28),
    row<CryptState, advapi32_CryptDecrypt>("CryptDecrypt", 0, 24),
    row<CryptState, advapi32_CryptDeriveKey>("CryptDeriveKey", 0, 20),
    row<CryptState, advapi32_CryptGetKeyParam>("CryptGetKeyParam", 0, 20),
    row<CryptState, advapi32_CryptSetKeyParam>("CryptSetKeyParam", 0, 16),
    row<CryptState, advapi32_CryptGenRandom>("CryptGenRandom", 57, 12),
    row<CryptState, advapi32_SystemFunction036>("SystemFunction036", 58, 8),
};

}  // namespace

/// Registers CryptEncrypt, CryptDecrypt, CryptDeriveKey, CryptGetKeyParam,
/// CryptGenRandom, SystemFunction036.
void add_crypto_cipher_exports(DllExports& exports) {
    static CryptState* s_state = &capi::crypt_state();
    // crypt_state() is never destroyed, so it outlives the registry.
    append_rows(exports, kCryptoCipherExports, *s_state);
}

} // namespace vitreo::winapi::advapi32
