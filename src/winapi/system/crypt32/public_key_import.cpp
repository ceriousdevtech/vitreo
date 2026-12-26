// SPDX-License-Identifier: LGPL-2.1-only

/// @file public_key_import.cpp
/// @brief CryptImportPublicKeyInfo (into a CryptoAPI provider) and
/// CryptImportPublicKeyInfoEx2 (into a CNG key).
///
/// Contract: Learn wincrypt!CryptImportPublicKeyInfo / Ex2; outputs and
/// errors measured on Windows 11 by tools/oracle_probe/
/// wine_staples_crypt_probe.c (imp_ / imp2_ rows, x86 = x64). Keys go to
/// the shared advapi32 CryptoAPI key table and the bcrypt ECC key table,
/// so CryptExportKey, BCryptExportKey and the signature APIs see them; RSA
/// keys for the CNG path go to the bcrypt RSA provider (bcrypt_rsa.cpp).

#include "crypt32.hpp"
#include "winapi/system/crypt32/crypt32_internal.hpp"
#include "winapi/advapi32/security/crypto_internal.hpp"
#include "winapi/system/bcrypt/bcrypt.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <span>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr u32 kCryptEUnknownAlgo = 0x80091002u;
constexpr u32 kNteBadData = 0x80090005u;

/// One DER element: its tag and contents, advancing `at`.
[[nodiscard]] u32 next_element(std::span<const u8> in, usize& at, u8& tag, std::span<const u8>& value) {
    if (at >= in.size()) return x509::kCryptEAsn1Eod;
    tag = in[at];
    if (at + 2 > in.size()) return x509::kCryptEAsn1Eod;
    usize length = in[at + 1];
    usize header = 2;
    if ((length & 0x80) != 0) {
        const usize n = length & 0x7F;
        if (n == 0 || n > 4) return x509::kCryptEAsn1Corrupt;
        if (at + 2 + n > in.size()) return x509::kCryptEAsn1Eod;
        length = 0;
        for (usize i = 0; i < n; ++i) length = (length << 8) | in[at + 2 + i];
        header += n;
    }
    if (at + header + length > in.size()) return x509::kCryptEAsn1Eod;
    value = in.subspan(at + header, length);
    at += header + length;
    return 0;
}

/// RSAPublicKey ::= SEQUENCE { modulus INTEGER, publicExponent INTEGER },
/// both returned big-endian without sign octets. Measured: a key that is
/// not a SEQUENCE (an EC point) is CRYPT_E_ASN1_BADTAG, a truncated one
/// CRYPT_E_ASN1_EOD.
[[nodiscard]] u32 decode_rsa_public_key(std::span<const u8> der, std::vector<u8>& n, std::vector<u8>& e) {
    usize at = 0;
    u8 tag = 0;
    std::span<const u8> seq;
    if (!der.empty() && der[0] != 0x30) return x509::kCryptEAsn1BadTag;
    if (const u32 rc = next_element(der, at, tag, seq)) return rc;
    usize inner = 0;
    std::span<const u8> value;
    for (std::vector<u8>* out : {&n, &e}) {
        if (const u32 rc = next_element(seq, inner, tag, value)) return rc;
        if (tag != 0x02) return x509::kCryptEAsn1BadTag;
        usize skip = 0;
        while (skip + 1 < value.size() && value[skip] == 0) ++skip;
        out->assign(value.begin() + static_cast<std::ptrdiff_t>(skip), value.end());
    }
    return 0;
}

struct SpkiView {
    std::string oid;
    std::vector<u8> parameters;
    std::vector<u8> key;
};

/// CERT_PUBLIC_KEY_INFO {CRYPT_ALGORITHM_IDENTIFIER Algorithm
/// {pszObjId; Parameters}; CRYPT_BIT_BLOB PublicKey}.
[[nodiscard]] SpkiView read_spki(Marshaler& m, GuestAddr info) {
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    auto blob = [&](GuestAddr at) {
        const u32 size = m.read_u32(at).value_or(0);
        const GuestAddr data = static_cast<GuestAddr>(m.read_ptr(at + ps).value_or(0));
        std::vector<u8> out(size);
        if (size != 0 && (data == 0 || m.memory().read_bytes(data, out.data(), size).is_err())) out.clear();
        return out;
    };
    SpkiView v;
    const GuestAddr oid = static_cast<GuestAddr>(m.read_ptr(info).value_or(0));
    if (oid != 0) v.oid = m.read_ansi_string(oid, 128).value_or(std::string{});
    v.parameters = blob(info + ps);
    v.key = blob(info + 3 * ps);
    return v;
}

} // namespace

// BOOL CryptImportPublicKeyInfo(HCRYPTPROV hCryptProv, DWORD
//     dwCertEncodingType, PCERT_PUBLIC_KEY_INFO pInfo, HCRYPTKEY* phKey)
// -- stdcall 16. Measured: *phKey is NULLed on failure; a provider handle
// that is not one is ERROR_INVALID_PARAMETER; an encoding type of 0 is
// ERROR_FILE_NOT_FOUND (no import function), any other is accepted; the
// algorithm OID is not looked at -- the key is read as an RSAPublicKey and
// imported as a CALG_RSA_KEYX public key, the PUBLICKEYBLOB CryptExportKey
// returns; success sets the last error to 0.
u32 Crypt32Manager::crypt_import_public_key_info(Marshaler& m) {
    constexpr u32 CALG_RSA_KEYX = 0xA400u;
    constexpr u8 PUBLICKEYBLOB = 0x06;
    const u32 provider = static_cast<u32>(m.arg(0));
    const u32 encoding = m.arg32(1);
    const GuestAddr info = m.arg_ptr(2);
    const GuestAddr out = m.arg_ptr(3);
    auto fail = [&](u32 error) {
        if (out != 0) (void)m.write_ptr(out, 0);
        set_last_error(error);
        return 0u;
    };
    if (out == 0 || info == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    auto& state = capi::crypt_state();
    {
        std::lock_guard<std::mutex> lock(state.mtx);
        if (!state.providers.contains(provider)) return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    if (encoding == 0) return fail(error_codes::ERROR_FILE_NOT_FOUND);
    const SpkiView spki = read_spki(m, info);
    std::vector<u8> n, e;
    if (const u32 rc = decode_rsa_public_key(spki.key, n, e)) return fail(rc);
    if (n.empty() || e.size() > 4) return fail(kNteBadData);
    capi::KeyCtx key;
    key.provider = provider;
    key.alg_id = CALG_RSA_KEYX;
    key.blob_type = PUBLICKEYBLOB;
    key.exportable = true;
    for (const u8 b : e) key.pubexp = (key.pubexp << 8) | b;
    key.modulus_be = std::move(n);
    u32 handle = 0;
    {
        std::lock_guard<std::mutex> lock(state.mtx);
        handle = state.next_key++;
        state.keys.emplace(handle, std::move(key));
    }
    (void)m.write_ptr(out, handle);
    set_last_error(0);
    return 1;
}

// BOOL CryptImportPublicKeyInfoEx2(DWORD dwCertEncodingType,
//     PCERT_PUBLIC_KEY_INFO pInfo, DWORD dwFlags, void* pvAuxInfo,
//     BCRYPT_KEY_HANDLE* phKey) -- stdcall 20. Measured: *phKey is NULLed on
// failure; an encoding type of 0 is ERROR_FILE_NOT_FOUND; an algorithm OID
// or named curve Windows has no CNG mapping for is CRYPT_E_UNKNOWN_ALGO; a
// truncated key CRYPT_E_ASN1_EOD; pvAuxInfo and undefined flags are not
// looked at. An id-ecPublicKey key on P-256 / P-384 / P-521 becomes an
// ECDSA key, or an ECDH key with CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG;
// success sets the last error to 0. Free the key with BCryptDestroyKey.
// An rsaEncryption key becomes an RSA-provider public key whatever the
// sign/encrypt flags (imp2_rsa_* rows: AlgorithmName "RSA", KeyLength the
// modulus size, BCRYPT_RSAPUBLIC_BLOB the SPKI's modulus and exponent).
u32 Crypt32Manager::crypt_import_public_key_info_ex2(Marshaler& m) {
    constexpr u32 CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG = 0x40000000u;
    const u32 encoding = m.arg32(0);
    const GuestAddr info = m.arg_ptr(1);
    const u32 flags = m.arg32(2);
    (void)m.arg_ptr(3);  // pvAuxInfo: reserved
    const GuestAddr out = m.arg_ptr(4);
    auto fail = [&](u32 error) {
        if (out != 0) (void)m.write_ptr(out, 0);
        set_last_error(error);
        return 0u;
    };
    if (out == 0 || info == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (encoding == 0) return fail(error_codes::ERROR_FILE_NOT_FOUND);
    const SpkiView spki = read_spki(m, info);
    if (spki.oid == "1.2.840.113549.1.1.1") {  // szOID_RSA_RSA
        std::vector<u8> n, e;
        if (const u32 rc = decode_rsa_public_key(spki.key, n, e)) return fail(rc);
        if (m_bcrypt == nullptr) return fail(error_codes::ERROR_FILE_NOT_FOUND);
        // A modulus or exponent BCryptImportKeyPair refuses (shorter than
        // 256 bits, longer than 16384, exponent above 2^64 - 1) is bad data.
        const u32 key = m_bcrypt->import_rsa_public_key(n, e);
        if (key == 0) return fail(kNteBadData);
        (void)m.write_ptr(out, key);
        set_last_error(0);
        return 1;
    }
    if (spki.oid != "1.2.840.10045.2.1") return fail(kCryptEUnknownAlgo);  // szOID_ECC_PUBLIC_KEY
    // Parameters: the named curve's OBJECT IDENTIFIER.
    i32 curve = -1;
    if (spki.parameters.size() >= 2 && spki.parameters[0] == 0x06 &&
        spki.parameters[1] + 2u == spki.parameters.size()) {
        const std::string name = x509::oid_to_string(
            std::span<const u8>(spki.parameters).subspan(2));
        if (name == "1.2.840.10045.3.1.7") curve = 0;   // NIST P-256
        else if (name == "1.3.132.0.34") curve = 1;     // NIST P-384
        else if (name == "1.3.132.0.35") curve = 2;     // NIST P-521
    }
    if (curve < 0) return fail(kCryptEUnknownAlgo);
    static constexpr usize kField[3] = {32, 48, 66};
    const usize field = kField[curve];
    // ECPoint: the uncompressed form 04 || X || Y.
    if (spki.key.size() != 1 + 2 * field || spki.key[0] != 0x04) return fail(kNteBadData);
    if (m_bcrypt == nullptr) return fail(error_codes::ERROR_FILE_NOT_FOUND);
    const std::span<const u8> point(spki.key);
    const bool ecdh = (flags & CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG) != 0;
    const u32 key = m_bcrypt->import_ecc_public_point(!ecdh, curve, point.subspan(1, field),
                                                      point.subspan(1 + field, field));
    if (key == 0) return fail(kNteBadData);
    (void)m.write_ptr(out, key);
    set_last_error(0);
    return 1;
}

} // namespace vitreo::winapi::crypt32
