// SPDX-License-Identifier: LGPL-2.1-only
/// @file oid_info.cpp
/// @brief See oid_info.hpp.

#include "winapi/system/crypt32/oid_info.hpp"

#include <charconv>

namespace vitreo::winapi::inline crypt32 {

namespace {

#include "winapi/system/crypt32/oid_info_table.inc"

OidInfo from_row(const OidInfoRow& r) {
    OidInfo o;
    o.group = r.group;
    o.oid = r.oid;
    o.name = r.name;
    o.value = r.value;
    o.extra.assign(reinterpret_cast<const u8*>(r.extra), reinterpret_cast<const u8*>(r.extra) + r.extra_size);
    o.cng = r.cng;
    o.cng_extra = r.cng_extra;
    return o;
}

char16_t fold(char16_t c) { return c >= u'A' && c <= u'Z' ? static_cast<char16_t>(c + 32) : c; }

bool equal_ci(std::u16string_view a, std::u16string_view b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i)
        if (fold(a[i]) != fold(b[i])) return false;
    return true;
}

std::optional<u32> dword(const std::vector<u8>& extra, usize index) {
    const usize at = index * 4;
    if (extra.size() < at + 4) return std::nullopt;
    return static_cast<u32>(extra[at]) | (static_cast<u32>(extra[at + 1]) << 8) |
           (static_cast<u32>(extra[at + 2]) << 16) | (static_cast<u32>(extra[at + 3]) << 24);
}

bool key_matches(u32 type, const OidInfo& e, const OidKey& key) {
    switch (type) {
        case CRYPT_OID_INFO_OID_KEY: return !key.oid.empty() && e.oid == key.oid;
        case CRYPT_OID_INFO_NAME_KEY: return equal_ci(e.name, key.text);
        case CRYPT_OID_INFO_ALGID_KEY: return e.value == key.algid[0];
        case CRYPT_OID_INFO_SIGN_KEY: return e.value == key.algid[0] && dword(e.extra, 0).value_or(0) == key.algid[1];
        case CRYPT_OID_INFO_CNG_ALGID_KEY: return !key.text.empty() && equal_ci(e.cng, key.text);
        case CRYPT_OID_INFO_CNG_SIGN_KEY: return equal_ci(e.cng, key.cng[0]) && equal_ci(e.cng_extra, key.cng[1]);
        default: return false;
    }
}

}  // namespace

usize builtin_main_count() { return std::size(kMainOidInfo); }
usize builtin_curve_count() { return std::size(kCurveOidInfo); }

std::optional<std::pair<std::string, u32>> parse_registered_key(std::string_view name) {
    const auto bang = name.rfind('!');
    if (bang == std::string_view::npos || bang == 0) return std::nullopt;
    u32 group = 0;
    const char* first = name.data() + bang + 1;
    const char* last = name.data() + name.size();
    auto [ptr, ec] = std::from_chars(first, last, group);
    if (ec != std::errc{} || ptr != last || first == last) return std::nullopt;
    return std::make_pair(std::string(name.substr(0, bang)), group);
}

std::vector<OidInfo> oid_info_table(const std::vector<RegisteredOidInfo>& registered) {
    std::vector<OidInfo> table;
    table.reserve(builtin_main_count() + builtin_curve_count() + registered.size());
    for (const auto& r : registered)
        if (r.flags & CRYPT_INSTALL_OID_INFO_BEFORE_FLAG) table.push_back(r.info);
    for (const auto& row : kMainOidInfo) table.push_back(from_row(row));
    for (const auto& r : registered)
        if (!(r.flags & CRYPT_INSTALL_OID_INFO_BEFORE_FLAG)) table.push_back(r.info);
    for (const auto& row : kCurveOidInfo) table.push_back(from_row(row));
    return table;
}

OidFindResult find_oid_info(const std::vector<OidInfo>& table, u32 key_type, const OidKey& key, u32 group_id) {
    const u32 type = key_type & ~CRYPT_OID_INFO_OID_KEY_FLAGS_MASK;
    const u32 key_flags = key_type & CRYPT_OID_INFO_OID_KEY_FLAGS_MASK;
    if (type < CRYPT_OID_INFO_OID_KEY || type > CRYPT_OID_INFO_CNG_SIGN_KEY) return OidFindResult{std::nullopt, true};
    const u32 group = group_id & 0xFFFFu;
    const u32 bits = (group_id & CRYPT_OID_INFO_OID_GROUP_BIT_LEN_MASK) >> CRYPT_OID_INFO_OID_GROUP_BIT_LEN_SHIFT;
    const bool prefer_cng = (group_id & CRYPT_OID_PREFER_CNG_ALGID_FLAG) != 0;
    std::optional<usize> first;
    for (usize i = 0; i < table.size(); ++i) {
        const OidInfo& e = table[i];
        if (group != 0 && e.group != group) continue;
        if (!key_matches(type, e, key)) continue;
        if (key_flags != 0 && e.group == CRYPT_PUBKEY_ALG_OID_GROUP_ID) {
            const u32 f = dword(e.extra, 0).value_or(0);
            if ((key_flags & CRYPT_OID_INFO_PUBKEY_SIGN_KEY_FLAG) && (f & CRYPT_OID_PUBKEY_ENCRYPT_ONLY_FLAG)) continue;
            if ((key_flags & CRYPT_OID_INFO_PUBKEY_ENCRYPT_KEY_FLAG) && (f & CRYPT_OID_PUBKEY_SIGN_ONLY_FLAG)) continue;
            if ((key_flags & CRYPT_OID_INFO_PUBKEY_PURE_KEY_FLAG) && (f & CRYPT_OID_PUBKEY_PREHASH_ONLY_FLAG)) continue;
            if ((key_flags & CRYPT_OID_INFO_PUBKEY_PREHASH_KEY_FLAG) && (f & CRYPT_OID_PUBKEY_PURE_ONLY_FLAG)) continue;
        }
        if (bits != 0 && e.group == CRYPT_ENCRYPT_ALG_OID_GROUP_ID) {
            const auto bit_len = dword(e.extra, 0);
            if (bit_len && *bit_len != bits) continue;
        }
        if (!prefer_cng) return OidFindResult{i, false};
        if (!first) first = i;
        if (!e.cng.empty()) return OidFindResult{i, false};
    }
    return OidFindResult{first, false};
}

}  // namespace vitreo::winapi::crypt32
