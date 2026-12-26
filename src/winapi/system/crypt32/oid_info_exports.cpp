// SPDX-License-Identifier: LGPL-2.1-only
/// @file oid_info_exports.cpp
/// @brief CryptFindOIDInfo and CryptEnumOIDInfo (oid_info.hpp) for the guest.
///
/// The process's entries are written once into one guest allocation as
/// CRYPT_OID_INFO records (wincrypt.h with CRYPT_OID_INFO_HAS_EXTRA_FIELDS:
/// 36 bytes x86, 64 bytes x64, cbSize as the probe reports) followed by their
/// strings and ExtraInfo bytes. The pointers handed out are constant and must
/// not be freed (Learn). Unset pwszCNGAlgid / pwszCNGExtraAlgid are L""
/// (wincrypt.h); an empty ExtraInfo has pbData NULL.

#include "crypt32.hpp"
#include "winapi/system/crypt32/guest_block.hpp"
#include "winapi/system/crypt32/oid_info.hpp"
#include "winapi/core/guest_text.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "capsule/registry/registry.hpp"

#include <cstdio>
#include <span>

namespace vitreo::winapi::inline crypt32 {

namespace {

constexpr wchar_t kRegisteredKey[] =
    L"SOFTWARE\\Microsoft\\Cryptography\\OID\\EncodingType 0\\CryptDllFindOIDInfo";

std::u16string to_u16(const std::wstring& w) { return std::u16string(w.begin(), w.end()); }

std::string narrow(const std::wstring& w) {
    std::string out;
    for (wchar_t c : w) out.push_back(static_cast<u32>(c) < 0x80 ? static_cast<char>(c) : '?');
    return out;
}

/// The registered entries in this process's registry view.
std::vector<RegisteredOidInfo> read_registered(capsule::Registry* registry) {
    std::vector<RegisteredOidInfo> out;
    if (registry == nullptr) return out;
    auto root = registry->open_key(capsule::HKEY_LOCAL_MACHINE, kRegisteredKey, false);
    if (root.is_err()) return out;
    auto names = registry->enum_keys(root.value());
    if (names.is_ok()) {
        for (const std::wstring& name : names.value()) {
            const auto parsed = parse_registered_key(narrow(name));
            if (!parsed) continue;
            auto key = registry->open_key(root.value(), name, false);
            if (key.is_err()) continue;
            RegisteredOidInfo r;
            r.info.oid = parsed->first;
            r.info.group = parsed->second;
            auto text = [&](const wchar_t* value) -> std::u16string {
                auto v = registry->query_value(key.value(), value);
                if (v.is_err()) return {};
                const auto* s = std::get_if<std::wstring>(&v.value().data);
                return s ? to_u16(*s) : std::u16string{};
            };
            auto number = [&](const wchar_t* value) -> u32 {
                auto v = registry->query_value(key.value(), value);
                if (v.is_err()) return 0;
                const auto* d = std::get_if<u32>(&v.value().data);
                return d ? *d : 0;
            };
            r.info.name = text(L"Name");
            if (!r.info.name.empty() && r.info.name[0] == u'@') {
                // An indirect string ("@<module>,-<id>"), which Windows
                // resolves from the module's resources.
                static bool logged = false;
                if (!logged) {
                    logged = true;
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED crypt32!CryptFindOIDInfo: indirect Name of "
                                         "registered OID %s left unresolved\n", r.info.oid.c_str());
                }
            }
            r.info.value = number(L"Algid");
            if (auto v = registry->query_value(key.value(), L"ExtraInfo"); v.is_ok()) {
                if (const auto* b = std::get_if<std::vector<u8>>(&v.value().data)) r.info.extra = *b;
            }
            r.info.cng = text(L"CNGAlgid");
            r.info.cng_extra = text(L"CNGExtraAlgid");
            r.flags = number(L"Flags");
            registry->close_key(key.value());
            out.push_back(std::move(r));
        }
    }
    registry->close_key(root.value());
    return out;
}

std::u16string read_u16(Marshaler& m, GuestAddr at) {
    return guest_text::read_u16z(m.memory(), at, 4096, guest_text::OnFault::Truncate, guest_text::OnCap::Truncate)
        .value_or(u"");
}

std::string read_ansi(Marshaler& m, GuestAddr at) {
    auto r = m.read_ansi_string(at);
    return r.is_ok() ? r.value() : std::string{};
}

}  // namespace

bool Crypt32Manager::ensure_oid_info(Marshaler& m) {
    if (m_oid_info_ready) return true;
    m_oid_info = oid_info_table(read_registered(m_registry));
    const bool is64 = m.cpu_is_64bit();
    GuestBlock block(is64);
    const u32 record = is64 ? 64u : 36u;
    const u32 ps = block.pointer_size();
    std::vector<u32> offsets;
    offsets.reserve(m_oid_info.size());
    for (usize i = 0; i < m_oid_info.size(); ++i) offsets.push_back(block.reserve(record, ps));
    for (usize i = 0; i < m_oid_info.size(); ++i) {
        const OidInfo& e = m_oid_info[i];
        const u32 at = offsets[i];
        const u32 group_at = at + 3 * ps;          // after cbSize (+pad), pszOID, pwszName
        block.put_u32(at, record);
        block.put_ptr(at + ps, block.add_cstring(e.oid));
        auto wide = [&](const std::u16string& s) {
            return block.add_wstring(std::span<const u16>(reinterpret_cast<const u16*>(s.data()), s.size()));
        };
        block.put_ptr(at + 2 * ps, wide(e.name));
        block.put_u32(group_at, e.group);
        block.put_u32(group_at + 4, e.value);
        block.put_blob(group_at + 8, e.extra);
        const u32 cng_at = group_at + 8 + (is64 ? 16u : 8u);
        block.put_ptr(cng_at, wide(e.cng));
        block.put_ptr(cng_at + ps, wide(e.cng_extra));
    }
    const GuestAddr base = alloc_guest(block.size());
    if (base == 0) return false;
    const std::vector<u8> bytes = block.resolve(base);
    if (m.memory().write_bytes(base, bytes.data(), bytes.size()).is_err()) return false;
    m_oid_info_addrs.clear();
    for (u32 off : offsets) m_oid_info_addrs.push_back(base + off);
    m_oid_info_ready = true;
    return true;
}

u64 Crypt32Manager::crypt_find_oid_info(Marshaler& m) {
    const u32 key_type = m.arg32(0);
    const GuestAddr pv = m.arg_ptr(1);
    const u32 group = m.arg32(2);
    std::lock_guard lock(m_oid_info_mutex);
    if (!ensure_oid_info(m)) return 0;
    OidKey key;
    switch (key_type & ~CRYPT_OID_INFO_OID_KEY_FLAGS_MASK) {
        case CRYPT_OID_INFO_OID_KEY: key.oid = read_ansi(m, pv); break;
        case CRYPT_OID_INFO_NAME_KEY:
        case CRYPT_OID_INFO_CNG_ALGID_KEY: key.text = read_u16(m, pv); break;
        case CRYPT_OID_INFO_ALGID_KEY: key.algid[0] = m.memory().read_u32(pv).value_or(0); break;
        case CRYPT_OID_INFO_SIGN_KEY:
            key.algid[0] = m.memory().read_u32(pv).value_or(0);
            key.algid[1] = m.memory().read_u32(pv + 4).value_or(0);
            break;
        case CRYPT_OID_INFO_CNG_SIGN_KEY: {
            const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
            const u64 a = m.cpu_is_64bit() ? m.memory().read_u64(pv).value_or(0) : m.memory().read_u32(pv).value_or(0);
            const u64 b = m.cpu_is_64bit() ? m.memory().read_u64(pv + ps).value_or(0)
                                           : m.memory().read_u32(pv + ps).value_or(0);
            key.cng[0] = read_u16(m, static_cast<GuestAddr>(a));
            key.cng[1] = read_u16(m, static_cast<GuestAddr>(b));
            break;
        }
        default: break;
    }
    const OidFindResult r = find_oid_info(m_oid_info, key_type, key, group);
    if (r.invalid_key_type) {
        set_last_error(0x80070057u);  // E_INVALIDARG, as the probe's "keytype/0" row reports
        return 0;
    }
    return r.index ? m_oid_info_addrs[*r.index] : 0;
}

u64 Crypt32Manager::crypt_enum_oid_info(Marshaler& m) {
    const u32 group = m.arg32(0);
    const GuestAddr arg = m.arg_ptr(2);
    const GuestAddr callback = m.arg_ptr(3);
    std::vector<GuestAddr> targets;
    {
        std::lock_guard lock(m_oid_info_mutex);
        if (!ensure_oid_info(m)) return 0;
        for (usize i = 0; i < m_oid_info.size(); ++i)
            if (group == 0 || m_oid_info[i].group == group) targets.push_back(m_oid_info_addrs[i]);
    }
    if (!m_guest_caller) {
        std::fprintf(stderr, "[vitreo] crypt32!CryptEnumOIDInfo: no guest caller to run the callback\n");
        return 0;
    }
    // dwFlags is reserved; Windows enumerates regardless ("enum flags1").
    for (GuestAddr info : targets) {
        const u64 args[2] = {info, arg};
        if ((m_guest_caller(callback, args, 2) & 0xFFFFFFFFu) == 0) return 0;  // "enum stop ret=0"
    }
    return 1;
}

}  // namespace vitreo::winapi::crypt32
