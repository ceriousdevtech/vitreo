// SPDX-License-Identifier: LGPL-2.1-only
/// @file ncrypt.cpp
/// @brief NCrypt.dll -- CNG key storage provider.
///
/// Microsoft Software Key Storage Provider for NIST ECDSA private keys.
///
/// Status values are measured on Windows 11 x86/x64 by
/// tools/oracle_probe/sspi_ncrypt_probe.c (see its .expected files).

#include "ncrypt.hpp"
#include "ncrypt_key_store.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/bcrypt/bcrypt_common.hpp"
#include "winapi/system/bcrypt/bcrypt_ecc_host.hpp"
#include "winapi/system/crypt32/crypt32.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "vitreo/case_fold.hpp"
#include <vitreo/secure_memory.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <iterator>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline ncrypt {

namespace {

// winerror.h / ntstatus.h.
constexpr u64 ERROR_SUCCESS_NT       = 0x00000000ULL;
constexpr u64 NTE_BAD_DATA           = 0x80090005ULL;
constexpr u64 NTE_BAD_SIGNATURE      = 0x80090006ULL;
constexpr u64 NTE_BAD_FLAGS          = 0x80090009ULL;
constexpr u64 NTE_BAD_KEY_STATE      = 0x8009000BULL;
constexpr u64 NTE_EXISTS             = 0x8009000FULL;
constexpr u64 NTE_PERM               = 0x80090010ULL;
constexpr u64 NTE_BAD_KEYSET         = 0x80090016ULL;
constexpr u64 NTE_INVALID_HANDLE     = 0x80090026ULL;
constexpr u64 NTE_INVALID_PARAMETER  = 0x80090027ULL;
constexpr u64 NTE_BUFFER_TOO_SMALL   = 0x80090028ULL;
constexpr u64 NTE_NOT_SUPPORTED      = 0x80090029ULL;
constexpr u64 STATUS_NOT_FOUND       = 0xC0000225ULL;  // unregistered provider name
// HRESULT_FROM_WIN32(RPC_X_NULL_REF_POINTER): NULL pszAlgId.
constexpr u64 HRESULT_RPC_X_NULL_REF_POINTER = 0x800706F4ULL;
constexpr u64 HRESULT_RPC_X_BAD_STUB_DATA = 0x800706F7ULL;

// ncrypt.h flags.
constexpr u32 NCRYPT_MACHINE_KEY_FLAG         = 0x00000020u;
constexpr u32 NCRYPT_SILENT_FLAG              = 0x00000040u;
constexpr u32 NCRYPT_OVERWRITE_KEY_FLAG       = 0x00000080u;
constexpr u32 NCRYPT_AUTHORITY_KEY_FLAG       = 0x00000100u;
constexpr u32 NCRYPT_NO_KEY_VALIDATION         = 0x00000008u;
constexpr u32 NCRYPT_IGNORE_DEVICE_STATE_FLAG = 0x00001000u;
constexpr u32 NCRYPT_EXTENDED_ERRORS_FLAG     = 0x10000000u;
constexpr u32 NCRYPT_IMPL_SOFTWARE_FLAG       = 0x00000002u;
constexpr u32 NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG = 0x00000002u;
constexpr u32 NCRYPT_ALLOW_SIGNING_FLAG       = 0x00000002u;
constexpr u32 NCRYPT_ALLOW_ALL_USAGES         = 0x00ffffffu;
constexpr u32 NCRYPT_PERSIST_FLAG             = 0x80000000u;
constexpr u32 NCRYPT_PERSIST_ONLY_FLAG        = 0x40000000u;

constexpr const char* kSoftwareKsp = "Microsoft Software Key Storage Provider";

namespace ecc = bcrypt::ecc_host;

struct Key {
    ~Key() {
        secure_erase(material.d);
    }
    ecc::Key material;
    std::optional<std::u16string> name;
    std::vector<u8> identity;
    u32 curve_bits{0};
    u32 reported_bits{0};
    u32 legacy_spec{0};
    u32 usage{NCRYPT_ALLOW_ALL_USAGES};
    u32 export_policy{0};
    bool machine{false};
    bool machine_authorized{false};
    bool publication_denied{false};
    bool generic{false};
    bool finalized{false};
};

struct NcryptState {
    explicit NcryptState(NcryptServices input) : services(std::move(input)) {}
    NcryptServices services;
    std::mutex mtx;
    std::set<u64> providers;
    std::map<u64, std::unique_ptr<Key>> keys;
    u64 next{0x4E430001ull};
};

bool is_provider(NcryptState& st, u64 handle) {
    std::lock_guard<std::mutex> lock(st.mtx);
    return st.providers.contains(handle);
}

void unimplemented_once(const std::string& what) {
    static std::mutex mtx;
    static std::set<std::string> seen;
    std::lock_guard<std::mutex> lock(mtx);
    if (seen.insert(what).second)
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED %s\n", what.c_str());
}

// Algorithms the Windows software KSP supports (NCryptIsAlgSupported ==
// ERROR_SUCCESS in sspi_ncrypt_probe.expected, plus the named-curve siblings).
// Hash algorithms are not KSP algorithms on Windows either.
bool windows_ksp_alg(std::string_view alg) {
    static constexpr const char* kAlgs[] = {
        "RSA", "DSA", "DH", "ECDSA", "ECDH", "ECDSA_P256", "ECDSA_P384",
        "ECDSA_P521", "ECDH_P256", "ECDH_P384", "ECDH_P521", "AES", "3DES",
    };
    for (const char* name : kAlgs) {
        if (ascii_iequals(alg, name)) return true;
    }
    return false;
}

// Key storage providers Windows registers that Vitreo does not have.
bool windows_provider(std::string_view name) {
    static constexpr const char* kNames[] = {
        "Microsoft Platform Crypto Provider",
        "Microsoft Smart Card Key Storage Provider",
        "Microsoft Passport Key Storage Provider",
    };
    for (const char* n : kNames) {
        if (ascii_iequals(name, n)) return true;
    }
    return false;
}

inline void fail(Marshaler& m, u32 nargs, u64 status) {
    for (u32 i = 0; i < nargs; ++i) (void)m.arg(i);
    m.set_return(status);
}

u64 write_bytes(Marshaler& m, GuestAddr out, u32 cb_out, GuestAddr pcb,
                const void* data, u32 size) {
    if (pcb == 0) return NTE_INVALID_PARAMETER;
    if (m.write_u32(pcb, size).is_err()) return NTE_INVALID_PARAMETER;
    if (out == 0) return ERROR_SUCCESS_NT;
    if (cb_out < size) return NTE_BUFFER_TOO_SMALL;
    const auto* bytes = static_cast<const u8*>(data);
    for (u32 i = 0; i < size; ++i) {
        if (m.write_u8(out + i, bytes[i]).is_err()) return NTE_INVALID_PARAMETER;
    }
    return ERROR_SUCCESS_NT;
}

u64 write_wide_property(Marshaler& m, GuestAddr out, u32 cb_out, GuestAddr pcb,
                        std::string_view ascii) {
    std::vector<u8> utf16((ascii.size() + 1) * 2, 0);
    for (usize i = 0; i < ascii.size(); ++i) {
        utf16[i * 2] = static_cast<u8>(ascii[i]);
    }
    return write_bytes(m, out, cb_out, pcb, utf16.data(),
                       static_cast<u32>(utf16.size()));
}

using bcrypt_common::read_name;
using bcrypt_common::u16_bytes;
using bcrypt_common::rd32;
using bcrypt_common::le32;

u32 algorithm_bits(std::u16string_view name) {
    if (ascii_iequals(name, u"ECDSA_P256")) return 256;
    if (ascii_iequals(name, u"ECDSA_P384")) return 384;
    if (ascii_iequals(name, u"ECDSA_P521")) return 521;
    return 0;
}

std::string_view algorithm_name(u32 bits) {
    switch (bits) {
        case 256: return "ECDSA_P256";
        case 384: return "ECDSA_P384";
        case 521: return "ECDSA_P521";
        default: return "ECDSA";
    }
}

void put_u32(std::vector<u8>& out, u32 value) {
    const auto bytes = le32(value);
    out.insert(out.end(), bytes.begin(), bytes.end());
}

struct SensitiveBuffer {
    std::vector<u8> data;
    ~SensitiveBuffer() {
        secure_erase(data);
    }
};

bool machine_key_access(const object_access::Token& token) {
    static constexpr u8 system_sid[] = {1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0};
    static constexpr u8 administrators[] = {1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 32, 2, 0, 0};
    if (!token.user_deny_only && std::ranges::equal(token.user, system_sid)) return true;
    for (const auto& group : token.groups) {
        if ((group.attributes & sync_access::SE_GROUP_ENABLED) != 0 &&
            (group.attributes & sync_access::SE_GROUP_USE_FOR_DENY_ONLY) == 0 &&
            std::ranges::equal(group.bytes, administrators)) return true;
    }
    return false;
}

u64 bind_identity(const NcryptServices& services, Key& key) {
    if (services.capsule_root.empty() || services.protector == nullptr || services.security == nullptr) {
        return NTE_BAD_KEY_STATE;
    }
    const auto token = services.security->effective_object_token();
    if (key.machine) key.machine_authorized = machine_key_access(token);
    if (!key.machine && (token.user.empty() || token.user_deny_only)) return NTE_PERM;
    key.identity.assign(services.capsule_root.begin(), services.capsule_root.end());
    key.identity.push_back(0);
    key.identity.push_back(key.machine ? 1 : 0);
    if (!key.machine) {
        put_u32(key.identity, static_cast<u32>(token.user.size()));
        key.identity.insert(key.identity.end(), token.user.begin(), token.user.end());
    }
    const auto canonical_name = u16_bytes(rtl_upcase(*key.name));
    key.identity.insert(key.identity.end(), canonical_name.begin(), canonical_name.end());
    return ERROR_SUCCESS_NT;
}

std::string unique_name(const NcryptServices& services, const Key& key) {
    const auto root = std::span<const u8>(reinterpret_cast<const u8*>(services.capsule_root.data()),
                                          services.capsule_root.size());
    const auto device = key_store_digest(root);
    return key_store_digest(key.identity).substr(0, 32) + '_' + device.substr(0, 8) + '-' +
           device.substr(8, 4) + '-' + device.substr(12, 4) + '-' + device.substr(16, 4) + '-' +
           device.substr(20, 12);
}

u64 store_status(KeyStoreResult result) {
    switch (result) {
        case KeyStoreResult::Success: return ERROR_SUCCESS_NT;
        case KeyStoreResult::Missing: return NTE_BAD_KEYSET;
        case KeyStoreResult::Failure: return NTE_BAD_KEY_STATE;
    }
    return NTE_BAD_KEY_STATE;
}

u64 write_persisted_key(const NcryptServices& services, KeyStoreFile& file, const Key& key) {
    std::vector<u8> existing;
    const auto prior = file.read(existing);
    if (prior == KeyStoreResult::Failure) return NTE_BAD_KEY_STATE;
    if (prior == KeyStoreResult::Success) {
        auto opened = services.protector->open_ncrypt_key(existing, key.identity);
        if (!opened) return NTE_BAD_KEY_STATE;
        secure_erase(*opened);
    }
    auto blob = ecc::ecdsa_blob(key.material, u"ECCPRIVATEBLOB");
    if (!blob) return NTE_BAD_KEY_STATE;
    SensitiveBuffer private_blob{std::move(*blob)};
    SensitiveBuffer plaintext;
    const auto name = u16_bytes(*key.name);
    plaintext.data.reserve(28 + name.size() + private_blob.data.size());
    put_u32(plaintext.data, key.curve_bits);
    put_u32(plaintext.data, key.reported_bits);
    put_u32(plaintext.data, key.legacy_spec);
    put_u32(plaintext.data, key.usage);
    put_u32(plaintext.data, key.export_policy);
    put_u32(plaintext.data, key.generic ? 1u : 0u);
    put_u32(plaintext.data, static_cast<u32>(name.size()));
    plaintext.data.insert(plaintext.data.end(), name.begin(), name.end());
    plaintext.data.insert(plaintext.data.end(), private_blob.data.begin(), private_blob.data.end());
    const auto sealed = services.protector->seal_ncrypt_key(plaintext.data, key.identity);
    if (!sealed) return NTE_BAD_KEY_STATE;
    // The duplicate-name check is at CreatePersistedKey. Two already
    // authorized provisional handles can each publish at FinalizeKey.
    return store_status(file.write(*sealed));
}

u64 read_persisted_key(const NcryptServices& services, KeyStoreFile& file, Key& key) {
    std::vector<u8> sealed;
    if (const auto result = file.read(sealed); result != KeyStoreResult::Success) {
        return store_status(result);
    }
    auto opened = services.protector->open_ncrypt_key(sealed, key.identity);
    if (!opened) return NTE_BAD_KEY_STATE;
    SensitiveBuffer plaintext{std::move(*opened)};
    const auto& bytes = plaintext.data;
    if (bytes.size() < 30) return NTE_BAD_KEY_STATE;
    const u32 name_size = rd32(bytes.data() + 24);
    if (name_size < 2 || name_size % 2 != 0 || name_size > bytes.size() - 28) return NTE_BAD_KEY_STATE;
    std::u16string name;
    for (usize i = 0; i + 2 < name_size; i += 2) {
        const auto unit = static_cast<char16_t>(bytes[28 + i] | (bytes[29 + i] << 8));
        if (unit == 0) return NTE_BAD_KEY_STATE;
        name.push_back(unit);
    }
    if (bytes[28 + name_size - 2] != 0 || bytes[28 + name_size - 1] != 0 ||
        !ordinal_iequals(name, *key.name)) return NTE_BAD_KEY_STATE;
    key.curve_bits = rd32(bytes.data());
    key.reported_bits = rd32(bytes.data() + 4);
    key.legacy_spec = rd32(bytes.data() + 8);
    key.usage = rd32(bytes.data() + 12);
    key.export_policy = rd32(bytes.data() + 16);
    key.generic = rd32(bytes.data() + 20) != 0;
    key.name = std::move(name);
    if (!ecc::load_ecdsa(key.curve_bits, std::span<const u8>(bytes).subspan(28 + name_size),
                        key.material)) return NTE_BAD_KEY_STATE;
    key.finalized = true;
    return ERROR_SUCCESS_NT;
}

u64 publish_handle(Marshaler& m, NcryptState& st, GuestAddr out, std::unique_ptr<Key> key) {
    const u64 handle = st.next++;
    if (m.write_ptr(out, handle).is_err()) return NTE_INVALID_PARAMETER;
    st.keys.emplace(handle, std::move(key));
    return ERROR_SUCCESS_NT;
}

// SECURITY_STATUS NCryptOpenStorageProvider(
//     NCRYPT_PROV_HANDLE* phProvider, LPCWSTR pszProviderName, DWORD dwFlags)
void ncrypt_NCryptOpenStorageProvider(Marshaler& m, NcryptState& st) {
            const GuestAddr ph = m.arg_ptr(0);
            const GuestAddr name_ptr = m.arg_ptr(1);
            const u32 flags = static_cast<u32>(m.arg(2));
            if (ph == 0) {
                m.set_return(NTE_INVALID_PARAMETER);
                return;
            }
            if ((flags & ~(NCRYPT_SILENT_FLAG | NCRYPT_IGNORE_DEVICE_STATE_FLAG)) != 0) {
                m.set_return(NTE_BAD_FLAGS);
                return;
            }
            if (name_ptr != 0) {
                const std::string name = m.read_wide_string(name_ptr).value_or("");
                if (!name.empty() && !ascii_iequals(name, kSoftwareKsp)) {
                    if (windows_provider(name))
                        unimplemented_once("ncrypt!NCryptOpenStorageProvider: " + name);
                    VITREO_TRACE(
                        "[ncrypt] NCryptOpenStorageProvider \"%s\" -> not found\n",
                        name.c_str());
                    m.set_return(STATUS_NOT_FOUND);
                    return;
                }
            }
            u64 handle = 0;
            {
                std::lock_guard<std::mutex> lock(st.mtx);
                handle = st.next++;
                st.providers.insert(handle);
            }
            if (m.write_ptr(ph, handle).is_err()) {
                std::lock_guard<std::mutex> lock(st.mtx);
                st.providers.erase(handle);
                m.set_return(NTE_INVALID_PARAMETER);
                return;
            }
            VITREO_TRACE("[ncrypt] NCryptOpenStorageProvider -> 0x%llx\n",
                         static_cast<unsigned long long>(handle));
            m.set_return(ERROR_SUCCESS_NT);
}

// SECURITY_STATUS NCryptOpenKey(NCRYPT_PROV_HANDLE hProvider,
//     NCRYPT_KEY_HANDLE* phKey, LPCWSTR pszKeyName, DWORD dwLegacyKeySpec,
//     DWORD dwFlags)
void ncrypt_NCryptOpenKey(Marshaler& m, NcryptState& st) {
    if (!is_provider(st, m.arg(0))) return m.set_return(NTE_INVALID_HANDLE);
    const u32 flags = m.arg32(4);
    if ((flags & ~(NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG |
                   NCRYPT_AUTHORITY_KEY_FLAG | NCRYPT_EXTENDED_ERRORS_FLAG)) != 0)
        return m.set_return(NTE_BAD_FLAGS);
    const GuestAddr out = m.arg_ptr(1);
    const u32 legacy = m.arg32(3);
    bool valid = false;
    auto name = read_name(m, m.arg_ptr(2), valid);
    if (!out || !valid || legacy > 2) return m.set_return(NTE_INVALID_PARAMETER);
    if (st.services.capsule_root.empty()) return m.set_return(NTE_BAD_KEYSET);
    auto key = std::make_unique<Key>();
    key->name = std::move(name);
    key->machine = (flags & NCRYPT_MACHINE_KEY_FLAG) != 0;
    if (const u64 rc = bind_identity(st.services, *key)) return m.set_return(rc);
    if (key->machine && !key->machine_authorized) return m.set_return(NTE_BAD_KEYSET);
    std::lock_guard lock(st.mtx);
    KeyStoreFile file(st.services.capsule_root, key->identity);
    if (const u64 rc = read_persisted_key(st.services, file, *key)) return m.set_return(rc);
    if (legacy != key->legacy_spec) return m.set_return(NTE_BAD_KEYSET);
    m.set_return(publish_handle(m, st, out, std::move(key)));
}

// SECURITY_STATUS NCryptCreatePersistedKey(NCRYPT_PROV_HANDLE hProvider,
//     NCRYPT_KEY_HANDLE* phKey, LPCWSTR pszAlgId, LPCWSTR pszKeyName,
//     DWORD dwLegacyKeySpec, DWORD dwFlags)          -- 24 bytes on x86
void ncrypt_NCryptCreatePersistedKey(Marshaler& m, NcryptState& st) {
    if (!is_provider(st, m.arg(0))) return m.set_return(NTE_INVALID_HANDLE);
    const GuestAddr out = m.arg_ptr(1);
    const u32 flags = m.arg32(5);
    if ((flags & ~(NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG | NCRYPT_OVERWRITE_KEY_FLAG)) != 0)
        return m.set_return(NTE_BAD_FLAGS);
    const u32 legacy = m.arg32(4);
    if (!out || legacy > 2) return m.set_return(NTE_INVALID_PARAMETER);
    if (!m.arg_ptr(2)) return m.set_return(HRESULT_RPC_X_NULL_REF_POINTER);
    bool valid = false;
    const auto algorithm = read_name(m, m.arg_ptr(2), valid);
    if (!valid) return m.set_return(NTE_INVALID_PARAMETER);
    auto key = std::make_unique<Key>();
    key->curve_bits = key->reported_bits = algorithm_bits(algorithm);
    key->generic = ascii_iequals(algorithm, u"ECDSA");
    if (!key->curve_bits && !key->generic) {
        const auto name = m.read_wide_string(m.arg_ptr(2)).value_or("");
        if (windows_ksp_alg(name)) unimplemented_once("ncrypt!NCryptCreatePersistedKey: " + name + " key");
        return m.set_return(NTE_NOT_SUPPORTED);
    }
    key->legacy_spec = legacy;
    key->machine = (flags & NCRYPT_MACHINE_KEY_FLAG) != 0;
    if (const GuestAddr name_ptr = m.arg_ptr(3)) {
        auto name = read_name(m, name_ptr, valid);
        if (!valid) return m.set_return(NTE_INVALID_PARAMETER);
        key->name = std::move(name);
        if (const u64 rc = bind_identity(st.services, *key)) return m.set_return(rc);
    }
    std::lock_guard lock(st.mtx);
    if (key->name && (!key->machine || key->machine_authorized)) {
        KeyStoreFile file(st.services.capsule_root, key->identity);
        std::vector<u8> existing;
        const auto found = file.read(existing);
        if (found == KeyStoreResult::Success && (flags & NCRYPT_OVERWRITE_KEY_FLAG) == 0)
            return m.set_return(NTE_EXISTS);
        if (found == KeyStoreResult::Failure) return m.set_return(NTE_BAD_KEY_STATE);
    }
    m.set_return(publish_handle(m, st, out, std::move(key)));
}

void ncrypt_NCryptFinalizeKey(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(m.arg(0));
    if (found == st.keys.end() || found->second->finalized) return m.set_return(NTE_INVALID_HANDLE);
    const u32 flags = m.arg32(1);
    if ((flags & ~(NCRYPT_NO_KEY_VALIDATION | NCRYPT_SILENT_FLAG)) != 0)
        return m.set_return(NTE_BAD_FLAGS);
    Key& key = *found->second;
    if (!key.curve_bits) return m.set_return(NTE_INVALID_PARAMETER);
    if (key.name && key.machine && !key.machine_authorized) {
        key.publication_denied = true;
        return m.set_return(NTE_PERM);
    }
    if (!ecc::generate_ecdsa(key.curve_bits, key.material)) return m.set_return(NTE_BAD_KEY_STATE);
    if (key.name) {
        KeyStoreFile file(st.services.capsule_root, key.identity);
        if (const u64 rc = write_persisted_key(st.services, file, key)) {
            secure_erase(key.material.d);
            key.material = {};
            return m.set_return(rc);
        }
    }
    key.finalized = true;
    m.set_return(ERROR_SUCCESS_NT);
}

void ncrypt_NCryptDeleteKey(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(m.arg(0));
    if (found == st.keys.end()) return m.set_return(NTE_INVALID_HANDLE);
    if ((m.arg32(1) & ~NCRYPT_SILENT_FLAG) != 0) return m.set_return(NTE_BAD_FLAGS);
    const Key& key = *found->second;
    if (key.publication_denied) return m.set_return(NTE_BAD_KEYSET);
    if (key.finalized && key.name) {
        KeyStoreFile file(st.services.capsule_root, key.identity);
        Key persisted;
        persisted.name = key.name;
        persisted.identity = key.identity;
        if (const u64 rc = read_persisted_key(st.services, file, persisted))
            return m.set_return(rc);
        // Software KSP deletion is bound to the authenticated container name
        // even if this handle was opened before an overwrite.
        if (const u64 rc = store_status(file.erase())) return m.set_return(rc);
    }
    st.keys.erase(found);
    m.set_return(ERROR_SUCCESS_NT);
}

// SECURITY_STATUS NCryptExportKey(NCRYPT_KEY_HANDLE hKey,
//     NCRYPT_KEY_HANDLE hExportKey, LPCWSTR pszBlobType,
//     NCryptBufferDesc* pParameterList, PBYTE pbOutput, DWORD cbOutput,
//     DWORD* pcbResult, DWORD dwFlags)                -- 32 bytes on x86
// SECURITY_STATUS NCryptCreateClaim(NCRYPT_KEY_HANDLE hSubjectKey,
//     NCRYPT_KEY_HANDLE hAuthorityKey, DWORD dwClaimType,
//     NCryptBufferDesc* pParameterList, PBYTE pbClaimBlob,
//     DWORD cbClaimBlob, DWORD* pcbResult, DWORD dwFlags) -- 32 on x86.
// Measured (chrome_delayload_probe claim_*): an invalid subject key is
// NTE_INVALID_HANDLE with *pcbResult untouched. No key handle exists
// here, so that is every call (a software-KSP key on Windows reaches
// NTE_NOT_SUPPORTED instead, with *pcbResult = 0).
void ncrypt_NCryptCreateClaim(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    if (!st.keys.contains(m.arg(0))) return fail(m, 8, NTE_INVALID_HANDLE);
    if (const GuestAddr result = m.arg_ptr(6)) (void)m.write_u32(result, 0);
    m.set_return(NTE_NOT_SUPPORTED);
}

void ncrypt_NCryptExportKey(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(m.arg(0));
    if (found == st.keys.end() || (m.arg(1) && !st.keys.contains(m.arg(1))))
        return m.set_return(NTE_INVALID_HANDLE);
    const GuestAddr result = m.arg_ptr(6);
    if (!result || m.write_u32(result, 0).is_err()) return m.set_return(NTE_INVALID_PARAMETER);
    if ((m.arg32(7) & ~NCRYPT_SILENT_FLAG) != 0) return m.set_return(NTE_BAD_FLAGS);
    const Key& key = *found->second;
    if (!key.finalized) return m.set_return(NTE_BAD_KEY_STATE);
    if (m.arg(1) || m.arg_ptr(3)) {
        unimplemented_once("ncrypt!NCryptExportKey: wrapped or parameterized ECC export");
        return m.set_return(NTE_NOT_SUPPORTED);
    }
    bool valid = false;
    const auto blob_type = read_name(m, m.arg_ptr(2), valid);
    if (!valid) return m.set_return(NTE_INVALID_PARAMETER);
    const bool private_blob = blob_type == u"ECCPRIVATEBLOB" ||
                              blob_type == u"ECCFULLPRIVATEBLOB" ||
                              blob_type == u"PRIVATEBLOB";
    if (private_blob && (key.export_policy & NCRYPT_ALLOW_PLAINTEXT_EXPORT_FLAG) == 0)
        return m.set_return(NTE_NOT_SUPPORTED);
    auto blob = ecc::ecdsa_blob(key.material, blob_type);
    if (!blob) return m.set_return(NTE_NOT_SUPPORTED);
    SensitiveBuffer bytes{std::move(*blob)};
    m.set_return(write_bytes(m, m.arg_ptr(4), m.arg32(5), result,
                             bytes.data.data(), static_cast<u32>(bytes.data.size())));
}

// SECURITY_STATUS NCryptImportKey(NCRYPT_PROV_HANDLE hProvider,
//     NCRYPT_KEY_HANDLE hImportKey, LPCWSTR pszBlobType,
//     NCryptBufferDesc* pParameterList, NCRYPT_KEY_HANDLE* phKey,
//     PBYTE pbData, DWORD cbData, DWORD dwFlags)      -- 32 bytes on x86
void ncrypt_NCryptImportKey(Marshaler& m, NcryptState& st) {
            const u64 provider = m.arg(0);
            (void)m.arg(1);
            const GuestAddr blob_ptr = m.arg_ptr(2);
            (void)m.arg(3); (void)m.arg(4); (void)m.arg(5);
            (void)m.arg32(6); (void)m.arg32(7);
            if (!is_provider(st, provider)) { m.set_return(NTE_INVALID_HANDLE); return; }
            const std::string blob =
                blob_ptr ? m.read_wide_string(blob_ptr).value_or("") : std::string{};
            unimplemented_once("ncrypt!NCryptImportKey: " + blob);
            m.set_return(NTE_NOT_SUPPORTED);
}

// SECURITY_STATUS NCryptFreeObject(NCRYPT_HANDLE hObject)
void ncrypt_NCryptFreeObject(Marshaler& m, NcryptState& st) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(st.mtx);
    const bool removed = st.providers.erase(handle) != 0 || st.keys.erase(handle) != 0;
    m.set_return(removed ? ERROR_SUCCESS_NT : NTE_INVALID_HANDLE);
}

u32 curve_bits_from_name(std::u16string_view name) {
    if (ascii_iequals(name, u"nistP256") || ascii_iequals(name, u"secP256r1") ||
        ascii_iequals(name, u"X962P256v1")) return 256;
    if (ascii_iequals(name, u"nistP384") || ascii_iequals(name, u"secP384r1")) return 384;
    if (ascii_iequals(name, u"nistP521") || ascii_iequals(name, u"secP521r1")) return 521;
    return 0;
}

// SECURITY_STATUS NCryptSetProperty(NCRYPT_HANDLE hObject,
//     LPCWSTR pszProperty, PBYTE pbInput, DWORD cbInput, DWORD dwFlags)
void ncrypt_NCryptSetProperty(Marshaler& m, NcryptState& st) {
    const u64 handle = m.arg(0);
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(handle);
    if (found == st.keys.end()) {
        return m.set_return(st.providers.contains(handle) ? NTE_NOT_SUPPORTED : NTE_INVALID_HANDLE);
    }
    bool valid = false;
    const auto property = read_name(m, m.arg_ptr(1), valid);
    if (!valid) return m.set_return(NTE_INVALID_PARAMETER);
    if ((m.arg32(4) & ~(NCRYPT_SILENT_FLAG | NCRYPT_PERSIST_FLAG | NCRYPT_PERSIST_ONLY_FLAG)) != 0)
        return m.set_return(NTE_BAD_FLAGS);
    if ((m.arg32(4) & NCRYPT_PERSIST_ONLY_FLAG) != 0) {
        unimplemented_once("ncrypt!NCryptSetProperty: arbitrary persistent properties");
        return m.set_return(NTE_NOT_SUPPORTED);
    }
    Key& key = *found->second;
    if ((m.arg32(4) & NCRYPT_PERSIST_FLAG) != 0 && !key.name)
        return m.set_return(NTE_BAD_KEY_STATE);
    if (property == u"ECCCurveName") {
        if (key.finalized) return m.set_return(NTE_BAD_KEY_STATE);
        if (!key.generic) return m.set_return(NTE_NOT_SUPPORTED);
        const u32 size = m.arg32(3);
        std::vector<u8> data;
        if (size == 0 || size > 8192 || !bcrypt_common::read_guest(m, m.arg_ptr(2), size, data))
            return m.set_return(NTE_BAD_DATA);
        const auto name = bcrypt_common::bounded_name(data);
        if (!name) return m.set_return(NTE_BAD_DATA);
        const u32 bits = curve_bits_from_name(*name);
        if (!bits) {
            unimplemented_once("ncrypt!NCryptSetProperty: unsupported ECC curve");
            return m.set_return(NTE_NOT_SUPPORTED);
        }
        key.curve_bits = key.reported_bits = bits;
        return m.set_return(ERROR_SUCCESS_NT);
    }
    if (property != u"Length" && property != u"Key Usage" && property != u"Export Policy")
        return m.set_return(NTE_NOT_SUPPORTED);
    if (key.finalized) return m.set_return(NTE_BAD_KEY_STATE);
    if (m.arg32(3) != sizeof(u32)) return m.set_return(NTE_BAD_DATA);
    const auto value = m.read_u32(m.arg_ptr(2));
    if (value.is_err()) return m.set_return(NTE_BAD_DATA);
    if (property == u"Length") {
        key.reported_bits = value.value();
        return m.set_return(key.reported_bits == key.curve_bits ? ERROR_SUCCESS_NT : NTE_NOT_SUPPORTED);
    }
    if (property == u"Export Policy") key.export_policy = value.value();
    else key.usage = value.value();
    m.set_return(ERROR_SUCCESS_NT);
}

// SECURITY_STATUS NCryptIsAlgSupported(
//     NCRYPT_PROV_HANDLE hProvider, LPCWSTR pszAlgId, DWORD dwFlags)
void ncrypt_NCryptIsAlgSupported(Marshaler& m, NcryptState& st) {
            const u64 handle = m.arg(0);
            const GuestAddr alg_ptr = m.arg_ptr(1);
            const u32 flags = static_cast<u32>(m.arg(2));
            if (!is_provider(st, handle)) {
                m.set_return(NTE_INVALID_HANDLE);
                return;
            }
            if (flags != 0 && flags != NCRYPT_SILENT_FLAG) {
                m.set_return(NTE_BAD_FLAGS);
                return;
            }
            if (alg_ptr == 0) {
                m.set_return(HRESULT_RPC_X_NULL_REF_POINTER);
                return;
            }
            const std::string alg = m.read_wide_string(alg_ptr).value_or("");
            if (ascii_iequals(alg, "ECDSA") || ascii_iequals(alg, "ECDSA_P256") ||
                ascii_iequals(alg, "ECDSA_P384") || ascii_iequals(alg, "ECDSA_P521")) {
                return m.set_return(ERROR_SUCCESS_NT);
            }
            if (windows_ksp_alg(alg))
                unimplemented_once("ncrypt!NCryptIsAlgSupported: " + alg + " keys");
            m.set_return(NTE_NOT_SUPPORTED);
}

// SECURITY_STATUS NCryptGetProperty(
//     NCRYPT_HANDLE, LPCWSTR pszProperty, PBYTE pbOutput,
//     DWORD cbOutput, DWORD* pcbResult, DWORD dwFlags)
void ncrypt_NCryptGetProperty(Marshaler& m, NcryptState& st) {
    const u64 handle = m.arg(0);
    const GuestAddr out = m.arg_ptr(2);
    const u32 cb_out = m.arg32(3);
    const GuestAddr result = m.arg_ptr(4);
    const u32 flags = m.arg32(5);
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(handle);
    const bool provider = st.providers.contains(handle);
    if ((flags & ~NCRYPT_SILENT_FLAG) != 0) {
        if (found != st.keys.end() && result) (void)m.write_u32(result, 0);
        return m.set_return(NTE_BAD_FLAGS);
    }
    if (!provider && found == st.keys.end()) return m.set_return(NTE_INVALID_HANDLE);
    bool valid = false;
    const auto property = read_name(m, m.arg_ptr(1), valid);
    if (!valid || !result) return m.set_return(NTE_INVALID_PARAMETER);

    const auto bytes = [&](const std::vector<u8>& data) {
        return write_bytes(m, out, cb_out, result, data.data(), static_cast<u32>(data.size()));
    };
    if (provider) {
        if (ascii_iequals(property, u"Name"))
            return m.set_return(write_wide_property(m, out, cb_out, result, kSoftwareKsp));
        if (ascii_iequals(property, u"Impl Type"))
            return m.set_return(bytes(le32(NCRYPT_IMPL_SOFTWARE_FLAG)));
    } else {
        const Key& key = *found->second;
        if (property == u"Name" && key.name) return m.set_return(bytes(u16_bytes(*key.name)));
        if (property == u"Unique Name" && key.finalized && key.name) {
            return m.set_return(write_wide_property(m, out, cb_out, result, unique_name(st.services, key)));
        }
        if (property == u"Algorithm Name") {
            return m.set_return(write_wide_property(m, out, cb_out, result,
                                                    key.generic ? "ECDSA" : algorithm_name(key.curve_bits)));
        }
        if (property == u"Algorithm Group")
            return m.set_return(write_wide_property(m, out, cb_out, result, "ECDSA"));
        if (property == u"Length") return m.set_return(bytes(le32(key.reported_bits)));
        if (property == u"Key Type")
            return m.set_return(bytes(le32(key.machine ? NCRYPT_MACHINE_KEY_FLAG : 0)));
        if (property == u"Export Policy") return m.set_return(bytes(le32(key.export_policy)));
        if (property == u"Key Usage") return m.set_return(bytes(le32(key.usage)));
        if (property == u"ECCCurveName" && key.generic && key.curve_bits != 0) {
            const char* curve = key.curve_bits == 256 ? "nistP256" :
                                key.curve_bits == 384 ? "nistP384" : "nistP521";
            return m.set_return(write_wide_property(m, out, cb_out, result, curve));
        }
    }
    (void)m.write_u32(result, 0);
    m.set_return(NTE_NOT_SUPPORTED);
}

// ECDSA operates on the leftmost min(hash length, curve order length) bits.
// The existing BCrypt helper performs the final order-bit truncation.
bool read_digest(Marshaler& m, GuestAddr address, u32 size, const Key& key,
                 std::vector<u8>& digest) {
    return bcrypt_common::read_guest(m, address, std::min<usize>(size, key.material.x.size()), digest);
}

void ncrypt_NCryptSignHash(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(m.arg(0));
    if (found == st.keys.end()) return m.set_return(NTE_INVALID_HANDLE);
    const GuestAddr hash = m.arg_ptr(2);
    const u32 hash_size = m.arg32(3);
    const GuestAddr output = m.arg_ptr(4);
    const u32 output_size = m.arg32(5);
    const GuestAddr result = m.arg_ptr(6);
    const u32 flags = m.arg32(7);
    if (!hash || (!output && output_size != 0)) return m.set_return(HRESULT_RPC_X_BAD_STUB_DATA);
    if (m.arg_ptr(1) != 0) return m.set_return(NTE_BAD_FLAGS);
    if (!result || m.write_u32(result, 0).is_err()) return m.set_return(NTE_INVALID_PARAMETER);
    if ((flags & ~NCRYPT_SILENT_FLAG) != 0) return m.set_return(NTE_INVALID_PARAMETER);
    const Key& key = *found->second;
    if (!key.finalized) return m.set_return(NTE_BAD_KEY_STATE);
    if ((key.usage & NCRYPT_ALLOW_SIGNING_FLAG) == 0) return m.set_return(NTE_PERM);
    if (output && hash_size == 0) return m.set_return(NTE_INVALID_PARAMETER);
    const u32 needed = static_cast<u32>(2 * key.material.x.size());
    (void)m.write_u32(result, needed);
    if (!output) return m.set_return(ERROR_SUCCESS_NT);
    if (output_size < needed) return m.set_return(NTE_BUFFER_TOO_SMALL);
    std::vector<u8> digest;
    if (!read_digest(m, hash, hash_size, key, digest)) return m.set_return(NTE_INVALID_PARAMETER);
    const auto signature = ecc::sign(key.material, digest);
    if (!signature) return m.set_return(NTE_BAD_KEY_STATE);
    m.set_return(bcrypt_common::write_guest(m, output, *signature)
        ? ERROR_SUCCESS_NT : NTE_INVALID_PARAMETER);
}

void ncrypt_NCryptVerifySignature(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    const auto found = st.keys.find(m.arg(0));
    if (found == st.keys.end()) return m.set_return(NTE_INVALID_HANDLE);
    const Key& key = *found->second;
    if (m.arg_ptr(1) != 0) return m.set_return(NTE_BAD_FLAGS);
    if (!key.finalized) return m.set_return(NTE_BAD_KEY_STATE);
    const auto hash = m.arg_ptr(2);
    const auto signature = m.arg_ptr(4);
    if (!hash || !signature) return m.set_return(HRESULT_RPC_X_BAD_STUB_DATA);
    if ((m.arg32(6) & ~NCRYPT_SILENT_FLAG) != 0 || m.arg32(3) == 0 ||
        m.arg32(5) != 2 * key.material.x.size()) return m.set_return(NTE_INVALID_PARAMETER);
    std::vector<u8> digest;
    std::vector<u8> bytes;
    if (!read_digest(m, hash, m.arg32(3), key, digest) ||
        !bcrypt_common::read_guest(m, signature, m.arg32(5), bytes))
        return m.set_return(NTE_INVALID_PARAMETER);
    const auto verifies = ecc::verify(key.material, digest, bytes);
    m.set_return(verifies ? (*verifies ? ERROR_SUCCESS_NT : NTE_BAD_SIGNATURE) : NTE_BAD_KEY_STATE);
}

// ECDSA keys cannot encrypt or decrypt. Preserve the dirty-tree argument
// ordering for invalid keys and use the measured BAD_ALGID for ECDSA.
void ncrypt_encryption(Marshaler& m, NcryptState& st) {
    std::lock_guard lock(st.mtx);
    if (!st.keys.contains(m.arg(0))) return fail(m, 8, NTE_INVALID_HANDLE);
    if (const GuestAddr result = m.arg_ptr(6)) (void)m.write_u32(result, 0);
    m.set_return(0x80090008u); // winerror.h NTE_BAD_ALGID
}

void ncrypt_NCryptEncrypt(Marshaler& m, NcryptState& st) { ncrypt_encryption(m, st); }
void ncrypt_NCryptDecrypt(Marshaler& m, NcryptState& st) { ncrypt_encryption(m, st); }

// Every ncrypt export, in registration order (thunk addresses follow it).
constexpr ExportRow<NcryptState> kNcryptExports[] = {
    row<NcryptState, ncrypt_NCryptOpenStorageProvider>("NCryptOpenStorageProvider", 92, 12),
    row<NcryptState, ncrypt_NCryptOpenKey>("NCryptOpenKey", 90, 20),
    row<NcryptState, ncrypt_NCryptCreatePersistedKey>("NCryptCreatePersistedKey", 67, 24),
    row<NcryptState, ncrypt_NCryptFinalizeKey>("NCryptFinalizeKey", 80, 8),
    row<NcryptState, ncrypt_NCryptDeleteKey>("NCryptDeleteKey", 71, 8),
    row<NcryptState, ncrypt_NCryptCreateClaim>("NCryptCreateClaim", 66, 32),
    row<NcryptState, ncrypt_NCryptExportKey>("NCryptExportKey", 79, 32),
    row<NcryptState, ncrypt_NCryptImportKey>("NCryptImportKey", 85, 32),
    row<NcryptState, ncrypt_NCryptFreeObject>("NCryptFreeObject", 82, 4),
    row<NcryptState, ncrypt_NCryptSetProperty>("NCryptSetProperty", 99, 20),
    row<NcryptState, ncrypt_NCryptIsAlgSupported>("NCryptIsAlgSupported", 86, 12),
    row<NcryptState, ncrypt_NCryptGetProperty>("NCryptGetProperty", 83, 24),
    row<NcryptState, ncrypt_NCryptSignHash>("NCryptSignHash", 100, 32),
    row<NcryptState, ncrypt_NCryptEncrypt>("NCryptEncrypt", 75, 32),
    row<NcryptState, ncrypt_NCryptDecrypt>("NCryptDecrypt", 70, 32),
    row<NcryptState, ncrypt_NCryptVerifySignature>("NCryptVerifySignature", 110, 28),
};

} // namespace

DllExports create_ncrypt_thunks(NcryptServices services) {
    DllExports exports;
    // Export ordinals come from the same native PE tables as the forwarders.
    exports.forwarders = {
#include "bcrypt_forwarders.inc"
    };
    exports.entries.reserve(std::size(kNcryptExports));
    append_rows(exports, kNcryptExports, std::make_shared<NcryptState>(std::move(services)));

    return exports;
}

} // namespace vitreo::winapi::ncrypt
