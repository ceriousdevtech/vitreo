// SPDX-License-Identifier: LGPL-2.1-only

/// @file crypto_provider_exports.cpp
/// @brief advapi32 legacy CryptoAPI providers: CryptEnumProvidersA/W,
/// CryptAcquireContextA/W, CryptReleaseContext and CryptContextAddRef.
///
/// Part of the legacy CryptoAPI shim; the other slices live in the
/// crypto_*_exports.cpp files and share crypto_internal.hpp.
///
/// Registration order is ABI-visible: thunk addresses follow entries[] order
/// and the by-name table keeps the last of any duplicate names. The call order
/// lives in security_registration.cpp; this file only supplies registrations.

#include "winapi/advapi32/security/crypto_internal.hpp"
#include "vitreo/case_fold.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/advapi32/registry/registry.hpp"
#include "capsule/registry/registry.hpp"
#include "winapi/advapi32/security/security_exports.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"

#include <memory>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace vitreo::winapi::inline advapi32 {

using namespace capi;

namespace {

// ---------------------------------------------------------------------------
// Legacy CryptoAPI provider catalogue (tools/oracle_probe/advapi_capi_probe):
// the RSA-family CSPs a Windows 10 box offers, with their PP_ENUMALGS /
// PP_ENUMALGS_EX records generated from the measurement.
// ---------------------------------------------------------------------------

constexpr CapiProviderInfo kCapiProviders[] = {
#include "winapi/advapi32/security/capi_providers.inc"
};

/// The provider CryptAcquireContext picks when pszProvider is NULL or "":
/// PROV_RSA_FULL -> Strong, PROV_RSA_AES -> AES, PROV_RSA_SCHANNEL -> SChannel
/// (probe acq_type_*).
[[nodiscard]] const CapiProviderInfo* capi_default_provider(u32 type) {
    const char* want = type == 1 ? "Microsoft Strong Cryptographic Provider"
                     : type == 24 ? "Microsoft Enhanced RSA and AES Cryptographic Provider"
                     : type == 12 ? "Microsoft RSA SChannel Cryptographic Provider"
                                  : nullptr;
    for (const auto& p : kCapiProviders) {
        if (want != nullptr && std::strcmp(p.name, want) == 0) return &p;
    }
    return nullptr;
}

} // namespace

} // namespace vitreo::winapi::advapi32

namespace vitreo::winapi::capi {

u32 acquire_verify_rsa_aes_provider() {
    // PROV_RSA_AES and CRYPT_VERIFYCONTEXT from wincrypt.h.
    constexpr u32 provider_type = 24;
    constexpr u32 verify_context = 0xf0000000;
    const auto* info = capi_default_provider(provider_type);
    if (!info) return 0;

    auto& state = crypt_state();
    std::lock_guard lock(state.mtx);
    const u32 handle = state.next_prov++;
    ProviderCtx ctx;
    ctx.type = provider_type;
    ctx.flags = verify_context;
    ctx.info = info;
    ctx.name = info->name;
    ctx.verify = true;
    state.providers.emplace(handle, std::move(ctx));
    return handle;
}

bool release_provider(u32 handle) {
    auto& state = crypt_state();
    std::lock_guard lock(state.mtx);
    const auto it = state.providers.find(handle);
    if (it == state.providers.end()) return false;
    if (--it->second.refs == 0) state.providers.erase(it);
    return true;
}

} // namespace vitreo::winapi::capi

namespace vitreo::winapi::inline advapi32 {

namespace {

/// What the provider exports reach: the security stubs (they outlive the
/// registry) and crypt_state() (never destroyed).
struct CryptoProviderCtx {
    SecurityStubs& stubs;
    CryptState* s_state;
};

constexpr char PROVIDER_NAME[] =
    "Microsoft Base Cryptographic Provider v1.0";
constexpr u32 PROV_RSA_FULL = 1;

// CryptEnumProvidersA / W
//
// Expose the standard base-provider identity for the subset Vitreo
// implements: contexts, CSPRNG, MD5/SHA hashes, RSA key blobs, and
// PKCS#1 signature creation/verification.
bool validate_enumeration(Marshaler& m) {
    constexpr u32 NTE_BAD_FLAGS = 0x80090009u;
    const GuestAddr reserved = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr size_ptr = m.arg_ptr(5);

    if (reserved != 0 || size_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }
    if (flags != 0) {
        set_last_error(NTE_BAD_FLAGS);
        m.set_return(0);
        return false;
    }
    return true;
}

void advapi32_CryptEnumProvidersA(Marshaler& m) {
    if (!validate_enumeration(m)) return;
    const u32 index = static_cast<u32>(m.arg(0));
    if (index != 0) {
        set_last_error(error_codes::ERROR_NO_MORE_ITEMS);
        m.set_return(0);
        return;
    }
    const GuestAddr type_ptr = m.arg_ptr(3);
    const GuestAddr name_ptr = m.arg_ptr(4);
    const GuestAddr size_ptr = m.arg_ptr(5);
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    constexpr u32 required = sizeof(PROVIDER_NAME);
    (void)m.write_u32(size_ptr, required);
    if (type_ptr != 0) (void)m.write_u32(type_ptr, PROV_RSA_FULL);
    if (name_ptr == 0) {
        m.set_return(1);
        return;
    }
    if (capacity < required) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        m.set_return(0);
        return;
    }
    (void)m.write_ansi_string(name_ptr, PROVIDER_NAME);
    VITREO_TRACE(
        "[advapi32] CryptEnumProvidersA(index=0) -> "
        "\"%s\" type=PROV_RSA_FULL\n",
        PROVIDER_NAME);
    m.set_return(1);
}

void advapi32_CryptEnumProvidersW(Marshaler& m) {
    if (!validate_enumeration(m)) return;
    const u32 index = static_cast<u32>(m.arg(0));
    if (index != 0) {
        set_last_error(error_codes::ERROR_NO_MORE_ITEMS);
        m.set_return(0);
        return;
    }
    const GuestAddr type_ptr = m.arg_ptr(3);
    const GuestAddr name_ptr = m.arg_ptr(4);
    const GuestAddr size_ptr = m.arg_ptr(5);
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    constexpr u32 required = sizeof(PROVIDER_NAME) * 2;
    (void)m.write_u32(size_ptr, required);
    if (type_ptr != 0) (void)m.write_u32(type_ptr, PROV_RSA_FULL);
    if (name_ptr == 0) {
        m.set_return(1);
        return;
    }
    if (capacity < required) {
        set_last_error(error_codes::ERROR_MORE_DATA);
        m.set_return(0);
        return;
    }
    (void)m.write_wide_string(name_ptr, PROVIDER_NAME);
    m.set_return(1);
}

// BOOL CryptAcquireContext{A,W}(HCRYPTPROV*, LPCTSTR pszContainer,
//   LPCTSTR pszProvider, DWORD dwProvType, DWORD dwFlags) -- 20.
// https://learn.microsoft.com/en-us/windows/win32/api/wincrypt/nf-wincrypt-cryptacquirecontextw
// tools/oracle_probe/advapi_capi_probe acq_*:
//  - NULL phProv -> ERROR_INVALID_PARAMETER;
//  - type 0 -> NTE_BAD_PROV_TYPE, a type with no CSP ->
//    NTE_PROV_TYPE_NOT_DEF; a provider name nobody installed ->
//    NTE_KEYSET_NOT_DEF, one of another type -> NTE_PROV_TYPE_NO_MATCH
//    (these leave *phProv alone); NULL/"" name -> the type's default
//    (Strong for PROV_RSA_FULL); names match case-insensitively and
//    PP_NAME echoes the caller's spelling;
//  - past that *phProv is zeroed; unknown flags -> NTE_BAD_FLAGS;
//    CRYPT_VERIFYCONTEXT with a container name or
//    CRYPT_DEFAULT_CONTAINER_OPTIONAL -> NTE_BAD_FLAGS, with
//    CRYPT_DELETEKEYSET -> ERROR_INVALID_PARAMETER, with
//    CRYPT_NEWKEYSET -> accepted;
//  - containers: open missing / delete missing -> NTE_BAD_KEYSET,
//    NEWKEYSET on an existing one -> NTE_EXISTS, DELETEKEYSET ->
//    TRUE with *phProv NULL (last error left ERROR_NO_MORE_FILES);
//  - success sets ERROR_SUCCESS.
// DSS / Diffie-Hellman CSPs (types 3, 13, 18) are not implemented.
void acquire_context(Marshaler& m, bool wide, SecurityStubs& stubs,
                     CryptState* s_state) {
    constexpr u32 NTE_BAD_FLAGS = 0x80090009u;
    constexpr u32 NTE_BAD_PROV_TYPE = 0x80090014u;
    constexpr u32 NTE_PROV_TYPE_NOT_DEF = 0x80090017u;
    constexpr u32 NTE_KEYSET_NOT_DEF = 0x80090019u;
    constexpr u32 NTE_PROV_TYPE_NO_MATCH = 0x8009001Bu;
    constexpr u32 NTE_BAD_KEYSET = 0x80090016u;
    constexpr u32 NTE_EXISTS = 0x8009000Fu;
    constexpr u32 CRYPT_VERIFYCONTEXT = 0xF0000000u;
    constexpr u32 CRYPT_NEWKEYSET = 0x00000008u;
    constexpr u32 CRYPT_DELETEKEYSET = 0x00000010u;
    constexpr u32 CRYPT_MACHINE_KEYSET = 0x00000020u;
    constexpr u32 CRYPT_SILENT = 0x00000040u;
    constexpr u32 CRYPT_DEFAULT_CONTAINER_OPTIONAL = 0x00000080u;
    constexpr u32 kKnownFlags = CRYPT_VERIFYCONTEXT | CRYPT_NEWKEYSET |
        CRYPT_DELETEKEYSET | CRYPT_MACHINE_KEYSET | CRYPT_SILENT |
        CRYPT_DEFAULT_CONTAINER_OPTIONAL;
    constexpr u32 ERROR_NO_MORE_FILES = 18;
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    const GuestAddr ph_prov = m.arg_ptr(0);
    const GuestAddr container_ptr = m.arg_ptr(1);
    const GuestAddr provider_ptr = m.arg_ptr(2);
    const u32 provider_type = m.arg32(3);
    const u32 flags = m.arg32(4);
    if (ph_prov == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (provider_type == 0) return fail(NTE_BAD_PROV_TYPE);

    auto read_text = [&](GuestAddr p) -> std::string {
        if (p == 0) return {};
        return (wide ? m.read_wide_string(p) : m.read_ansi_string(p)).value_or("");
    };
    // Provider lookup by name, else the type's default.
    const std::string requested_name = read_text(provider_ptr);
    const CapiProviderInfo* info = nullptr;
    std::string name;
    if (!requested_name.empty()) {
        // Every CSP a Windows 10 box registers, with its type, so an
        // unimplemented one reports NTE_PROV_TYPE_NO_MATCH /
        // NTE_PROV_TYPE_NOT_DEF like a missing type would.
        static const std::pair<const char*, u32> kInstalled[] = {
            {"microsoft base cryptographic provider v1.0", 1},
            {"microsoft enhanced cryptographic provider v1.0", 1},
            {"microsoft strong cryptographic provider", 1},
            {"microsoft enhanced rsa and aes cryptographic provider", 24},
            {"microsoft rsa schannel cryptographic provider", 12},
            {"microsoft base dss cryptographic provider", 3},
            {"microsoft base dss and diffie-hellman cryptographic provider", 13},
            {"microsoft enhanced dss and diffie-hellman cryptographic provider", 13},
            {"microsoft dh schannel cryptographic provider", 18},
        };
        const std::string want = ascii_to_lower(requested_name);
        u32 installed_type = 0;
        for (const auto& [n, t] : kInstalled) {
            if (want == n) installed_type = t;
        }
        if (installed_type == 0) return fail(NTE_KEYSET_NOT_DEF);
        if (installed_type != provider_type) return fail(NTE_PROV_TYPE_NO_MATCH);
        for (const auto& p : kCapiProviders) {
            if (ascii_to_lower(p.name) == want) info = &p;
        }
        name = requested_name;
    } else {
        info = capi_default_provider(provider_type);
        if (info != nullptr) name = info->name;
    }
    if (info == nullptr) {
        if (provider_type == 3 || provider_type == 13 || provider_type == 18) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED advapi32!CryptAcquireContext: "
                             "DSS / Diffie-Hellman CSP (type %u)\n", provider_type);
            }
        }
        return fail(NTE_PROV_TYPE_NOT_DEF);
    }

    (void)m.write_ptr(ph_prov, 0);
    if ((flags & ~kKnownFlags) != 0) return fail(NTE_BAD_FLAGS);
    const bool verify = (flags & CRYPT_VERIFYCONTEXT) == CRYPT_VERIFYCONTEXT;
    const bool machine = (flags & CRYPT_MACHINE_KEYSET) != 0;
    std::string container = read_text(container_ptr);
    if (verify) {
        if (container_ptr != 0 || (flags & CRYPT_DEFAULT_CONTAINER_OPTIONAL) != 0) {
            return fail(NTE_BAD_FLAGS);
        }
        if ((flags & CRYPT_DELETEKEYSET) != 0) {
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
    }

    std::lock_guard<std::mutex> lock(s_state->mtx);
    std::string user;
    {
        u32 size = 256;
        (void)stubs.get_user_name_a(user, size);
    }
    if (!s_state->default_container_seeded) {
        s_state->containers[0].insert(user);
        s_state->default_container_seeded = true;
    }
    if (!verify) {
        if (container.empty()) container = user;
        auto& set = s_state->containers[machine ? 1 : 0];
        const bool exists = set.contains(container);
        if ((flags & CRYPT_DELETEKEYSET) != 0) {
            if (!exists) return fail(NTE_BAD_KEYSET);
            set.erase(container);
            set_last_error(ERROR_NO_MORE_FILES);
            m.set_return(1);   // *phProv stays NULL
            return;
        }
        if ((flags & CRYPT_NEWKEYSET) != 0) {
            if (exists) return fail(NTE_EXISTS);
            set.insert(container);
        } else if (!exists) {
            return fail(NTE_BAD_KEYSET);
        }
    }
    const u32 h = s_state->next_prov++;
    ProviderCtx provider_ctx;
    provider_ctx.type = provider_type;
    provider_ctx.flags = flags;
    provider_ctx.container = verify ? std::string{} : container;
    provider_ctx.info = info;
    provider_ctx.name = name;
    provider_ctx.verify = verify;
    s_state->providers.emplace(h, std::move(provider_ctx));
    (void)m.write_ptr(ph_prov, h);
    VITREO_TRACE("[advapi32] CryptAcquireContext%s(type=%u \"%s\" flags=0x%x) -> 0x%x\n",
                 wide ? "W" : "A", provider_type, name.c_str(), flags, h);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
}

void advapi32_CryptAcquireContextA(Marshaler& m, CryptoProviderCtx& c) {
    acquire_context(m, false, c.stubs, c.s_state);
}

void advapi32_CryptAcquireContextW(Marshaler& m, CryptoProviderCtx& c) {
    acquire_context(m, true, c.stubs, c.s_state);
}

// BOOL CryptReleaseContext(HCRYPTPROV, DWORD dwFlags) -- 8. Probe
// release_*: an unknown handle -> ERROR_INVALID_PARAMETER; non-zero
// flags -> NTE_BAD_FLAGS but the reference is still released; each
// CryptContextAddRef needs its own release.
void advapi32_CryptReleaseContext(Marshaler& m) {
    constexpr u32 NTE_BAD_FLAGS = 0x80090009u;
    const u32 provider = static_cast<u32>(m.arg(0));
    const u32 flags = m.arg32(1);
    if (!capi::release_provider(provider)) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (flags != 0) {
        set_last_error(NTE_BAD_FLAGS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL CryptContextAddRef(HCRYPTPROV, DWORD* pdwReserved, DWORD
// dwFlags) -- 12. Reserved must be NULL and flags 0, else
// ERROR_INVALID_PARAMETER, as for an unknown handle (probe addref_*).
void advapi32_CryptContextAddRef(Marshaler& m, CryptoProviderCtx& c) {
    CryptState* s_state = c.s_state;
    const u32 provider = static_cast<u32>(m.arg(0));
    const GuestAddr reserved = m.arg_ptr(1);
    const u32 flags = m.arg32(2);
    std::lock_guard<std::mutex> lock(s_state->mtx);
    const auto it = s_state->providers.find(provider);
    if (it == s_state->providers.end() || reserved != 0 || flags != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    ++it->second.refs;
    m.set_return(1);
}

// BOOL CryptGetDefaultProvider{A,W}(DWORD dwProvType, DWORD* pdwReserved,
//   DWORD dwFlags, LPTSTR pszProvName, DWORD* pcbProvName) -- 20.
// Learn CryptGetDefaultProvider; measured in
// tools/oracle_probe/advapi_safer/capi_default_safer_probe{32,64}.expected:
//  - pdwReserved or pcbProvName NULL -> ERROR_INVALID_PARAMETER; flags other
//    than 0, CRYPT_MACHINE_DEFAULT, CRYPT_USER_DEFAULT -> NTE_BAD_FLAGS;
//  - a type with no default (any type without a "Type NNN" key, 0, and
//    everything past 999) -> ERROR_INVALID_PARAMETER;
//  - the machine default is HKLM\SOFTWARE\Microsoft\Cryptography\Defaults\
//    Provider Types\Type NNN "Name"; CRYPT_USER_DEFAULT takes HKCU\Software\
//    Microsoft\Cryptography\Provider Type NNN "Name" when the user set one
//    and the machine default otherwise;
//  - *pcbProvName is the size in bytes with the terminator (both forms); a
//    NULL buffer reports it with TRUE, a short one ERROR_MORE_DATA;
//  - success leaves the last error alone.
std::optional<std::wstring> default_provider_name(SecurityStubs& stubs, u32 type, bool user) {
    RegistryThunks* thunks = stubs.registry();
    if (thunks == nullptr || type == 0 || type > 999) return std::nullopt;
    capsule::Registry& reg = thunks->capsule_registry();
    char digits[8];
    std::snprintf(digits, sizeof digits, "%03u", type);
    const std::wstring nnn(digits, digits + std::strlen(digits));
    const auto read = [&](capsule::RegHandle root, const std::wstring& path) -> std::optional<std::wstring> {
        auto key = reg.open_key(root, path, false);
        if (key.is_err()) return std::nullopt;
        auto value = reg.query_value(key.value(), L"Name");
        reg.close_key(key.value());
        if (value.is_err()) return std::nullopt;
        const auto* text = std::get_if<std::wstring>(&value.value().data);
        if (text == nullptr) return std::nullopt;
        return *text;
    };
    if (user) {
        if (auto name = read(capsule::HKEY_CURRENT_USER, L"Software\\Microsoft\\Cryptography\\Provider Type " + nnn))
            return name;
    }
    return read(capsule::HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\Microsoft\\Cryptography\\Defaults\\Provider Types\\Type " + nnn);
}

void get_default_provider(Marshaler& m, CryptoProviderCtx& c, bool wide) {
    constexpr u32 NTE_BAD_FLAGS = 0x80090009u;
    constexpr u32 CRYPT_MACHINE_DEFAULT = 1, CRYPT_USER_DEFAULT = 2;
    const u32 type = static_cast<u32>(m.arg(0));
    const GuestAddr reserved = m.arg_ptr(1);
    const u32 flags = static_cast<u32>(m.arg(2));
    const GuestAddr name_ptr = m.arg_ptr(3);
    const GuestAddr size_ptr = m.arg_ptr(4);
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    if (reserved != 0 || size_ptr == 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
    if (flags != 0 && flags != CRYPT_MACHINE_DEFAULT && flags != CRYPT_USER_DEFAULT) return fail(NTE_BAD_FLAGS);
    const auto name = default_provider_name(c.stubs, type, flags == CRYPT_USER_DEFAULT);
    if (!name) return fail(error_codes::ERROR_INVALID_PARAMETER);
    std::string ansi;
    for (wchar_t ch : *name) ansi.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
    const u32 need = wide ? static_cast<u32>((name->size() + 1) * 2) : static_cast<u32>(ansi.size() + 1);
    const u32 capacity = m.read_u32(size_ptr).value_or(0);
    (void)m.write_u32(size_ptr, need);
    if (name_ptr == 0) {
        m.set_return(1);
        return;
    }
    if (capacity < need) return fail(error_codes::ERROR_MORE_DATA);
    if (wide) {
        for (usize i = 0; i <= name->size(); ++i)
            (void)m.write_u16(name_ptr + i * 2, i < name->size() ? static_cast<u16>((*name)[i]) : 0);
    } else {
        (void)m.write_ansi_string(name_ptr, ansi);
    }
    m.set_return(1);
}

void advapi32_CryptGetDefaultProviderA(Marshaler& m, CryptoProviderCtx& c) { get_default_provider(m, c, false); }
void advapi32_CryptGetDefaultProviderW(Marshaler& m, CryptoProviderCtx& c) { get_default_provider(m, c, true); }

constexpr ExportRow<CryptoProviderCtx> kCryptoProviderExports[] = {
    row<CryptoProviderCtx, advapi32_CryptEnumProvidersA>("CryptEnumProvidersA", 0, 24),
    row<CryptoProviderCtx, advapi32_CryptEnumProvidersW>("CryptEnumProvidersW", 0, 24),
    row<CryptoProviderCtx, advapi32_CryptAcquireContextA>("CryptAcquireContextA", 50, 20),
    row<CryptoProviderCtx, advapi32_CryptAcquireContextW>("CryptAcquireContextW", 51, 20),
    row<CryptoProviderCtx, advapi32_CryptReleaseContext>("CryptReleaseContext", 52, 8),
    row<CryptoProviderCtx, advapi32_CryptContextAddRef>("CryptContextAddRef", 0, 12),
    row<CryptoProviderCtx, advapi32_CryptGetDefaultProviderA>("CryptGetDefaultProviderA", 0, 20),
    row<CryptoProviderCtx, advapi32_CryptGetDefaultProviderW>("CryptGetDefaultProviderW", 0, 20),
};

}  // namespace

/// Registers CryptEnumProvidersA/W, CryptAcquireContextA/W,
/// CryptReleaseContext, CryptContextAddRef.
void add_crypto_provider_exports(DllExports& exports, SecurityStubs& stubs) {
    // ====================================================================
    // Legacy CryptoAPI hash + RNG shim
    //
    // bcrypt.dll already provides full SHA1/SHA256/MD5/HMAC via
    // CommonCrypto.  Many older Windows binaries (and parts of MSVC CRT)
    // still resolve advapi32!Crypt* exports -- without these registrations
    // the IAT fails and the app crashes.  We back the API with our own
    // CommonCrypto contexts so it works end-to-end.
    // ====================================================================

    static CryptState* s_state = &capi::crypt_state();
    auto ctx = std::make_shared<CryptoProviderCtx>(CryptoProviderCtx{stubs, s_state});
    append_rows(exports, kCryptoProviderExports, std::move(ctx));
}

} // namespace vitreo::winapi::advapi32
