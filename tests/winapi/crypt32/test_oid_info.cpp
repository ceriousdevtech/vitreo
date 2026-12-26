/// @file test_oid_info.cpp
/// @brief CryptFindOIDInfo / CryptEnumOIDInfo against Windows 11.
///
/// Replays tests/oracle_data/crypt_oid_info_probe{32,64}.expected: the table
/// (with the registered entries the oracle had, at their place) must equal
/// Windows' enumeration field by field, and every recorded CryptFindOIDInfo
/// query must return the same entry (or NULL / E_INVALIDARG).

#include "winapi/system/crypt32/oid_info.hpp"

#include <gtest/gtest.h>

#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi::crypt32;

namespace {

std::vector<std::string> split(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : line) {
        if (c == '\t') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

std::u16string unescape(const std::string& s) {
    std::u16string out;
    for (usize i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 5 < s.size() + 0 && s[i + 1] == 'u') {
            out.push_back(static_cast<char16_t>(std::stoul(s.substr(i + 2, 4), nullptr, 16)));
            i += 5;
        } else {
            out.push_back(static_cast<unsigned char>(s[i]));
        }
    }
    return out;
}

struct Probe {
    std::vector<OidInfo> entries;
    std::vector<std::pair<std::string, std::string>> finds;
};

Probe load(const char* file) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
    Probe p;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto f = split(line);
        if (f[0] == "entry" && f.size() >= 10) {
            OidInfo e;
            e.group = static_cast<u32>(std::stoul(f[3]));
            e.oid = f[4];
            e.name = unescape(f[5]);
            e.value = static_cast<u32>(std::stoul(f[6], nullptr, 16));
            if (f[7] != "-")
                for (usize i = 0; i + 1 < f[7].size(); i += 2)
                    e.extra.push_back(static_cast<u8>(std::stoul(f[7].substr(i, 2), nullptr, 16)));
            e.cng = unescape(f[8]);
            e.cng_extra = unescape(f[9]);
            p.entries.push_back(std::move(e));
        } else if (f[0] == "find" && f.size() >= 3) {
            p.finds.emplace_back(f[1], f[2]);
        }
    }
    return p;
}

bool same(const OidInfo& a, const OidInfo& b) {
    return a.group == b.group && a.oid == b.oid && a.name == b.name && a.value == b.value && a.extra == b.extra &&
           a.cng == b.cng && a.cng_extra == b.cng_extra;
}

void replay(const char* file) {
    const Probe p = load(file);
    ASSERT_GT(p.entries.size(), builtin_main_count() + builtin_curve_count());
    // The oracle's registered entries sit between the main and curve tables.
    std::vector<RegisteredOidInfo> registered;
    const usize reg_count = p.entries.size() - builtin_main_count() - builtin_curve_count();
    for (usize i = 0; i < reg_count; ++i) registered.push_back({p.entries[builtin_main_count() + i], 0});
    const auto table = oid_info_table(registered);
    ASSERT_EQ(table.size(), p.entries.size());
    for (usize i = 0; i < table.size(); ++i) EXPECT_TRUE(same(table[i], p.entries[i])) << file << " entry " << i;

    std::map<std::string, std::string> results(p.finds.begin(), p.finds.end());
    usize checked = 0;
    for (const auto& [label, want] : p.finds) {
        std::vector<std::string> parts;
        std::stringstream ss(label);
        std::string part;
        while (std::getline(ss, part, '/')) parts.push_back(part);
        OidKey key;
        u32 type = 0, group = 0;
        auto entry = [&](usize at) -> const OidInfo& { return p.entries[std::stoul(parts[at])]; };
        auto set_key = [&](const std::string& kind, const OidInfo& e) {
            if (kind == "oid") { type = CRYPT_OID_INFO_OID_KEY; key.oid = e.oid; }
            else if (kind == "name") { type = CRYPT_OID_INFO_NAME_KEY; key.text = e.name; }
            else if (kind == "algid") { type = CRYPT_OID_INFO_ALGID_KEY; key.algid[0] = e.value; }
            else if (kind == "cng") { type = CRYPT_OID_INFO_CNG_ALGID_KEY; key.text = e.cng; }
            else if (kind == "sign") {
                type = CRYPT_OID_INFO_SIGN_KEY;
                key.algid[0] = e.value;
                key.algid[1] = e.extra.size() >= 4 ? (e.extra[0] | (e.extra[1] << 8) | (e.extra[2] << 16) |
                                                      (static_cast<u32>(e.extra[3]) << 24))
                                                   : 0;
            } else if (kind == "cngsign") {
                type = CRYPT_OID_INFO_CNG_SIGN_KEY;
                key.cng[0] = e.cng;
                key.cng[1] = e.cng_extra;
            }
        };
        const std::string& head = parts[0];
        if (parts.size() == 3 && (head == "oid" || head == "name" || head == "algid" || head == "cng" ||
                                   head == "sign" || head == "cngsign") &&
            std::isdigit(static_cast<unsigned char>(parts[1][0]))) {
            const OidInfo& e = entry(1);
            set_key(head, e);
            group = parts[2] == "own" ? (head == "sign" || head == "cngsign" ? 4u : e.group) : 0u;
        } else if (head.rfind("flag", 0) == 0) {
            set_key(parts[1], entry(2));
            type |= static_cast<u32>(std::stoul(head.substr(4), nullptr, 16));
            group = CRYPT_PUBKEY_ALG_OID_GROUP_ID;
        } else if (head.rfind("bits", 0) == 0) {
            set_key(parts[1], entry(2));
            group = CRYPT_ENCRYPT_ALG_OID_GROUP_ID | (static_cast<u32>(std::stoul(head.substr(4))) << 16);
        } else if (head == "prefercng") {
            const OidInfo& e = entry(2);
            set_key(parts[1], e);
            group = CRYPT_OID_PREFER_CNG_ALGID_FLAG | (parts.size() > 3 ? e.group : 0u);
        } else if (head == "nods") {
            const OidInfo& e = entry(2);
            set_key("oid", e);
            group = CRYPT_OID_DISABLE_SEARCH_DS_FLAG | e.group;
        } else if (label == "name/case/sha256") { type = CRYPT_OID_INFO_NAME_KEY; key.text = u"sHa256"; }
        else if (label == "name/case/rsa") { type = CRYPT_OID_INFO_NAME_KEY; key.text = u"rsa"; }
        else if (label == "cng/case/sha256") { type = CRYPT_OID_INFO_CNG_ALGID_KEY; key.text = u"sha256"; }
        else if (label == "oid/unknown") { type = CRYPT_OID_INFO_OID_KEY; key.oid = "1.2.3.4.5.6.7.8.9"; }
        else if (label == "oid/empty") { type = CRYPT_OID_INFO_OID_KEY; key.oid = ""; }
        else if (label == "name/unknown") { type = CRYPT_OID_INFO_NAME_KEY; key.text = u"no such name"; }
        else if (label == "name/empty") { type = CRYPT_OID_INFO_NAME_KEY; key.text = u""; }
        else if (label == "algid/unknown") { type = CRYPT_OID_INFO_ALGID_KEY; key.algid[0] = 0x1234; }
        else if (label == "algid/zero") { type = CRYPT_OID_INFO_ALGID_KEY; key.algid[0] = 0; }
        else if (label == "keytype/0") { type = 0; key.oid = "1.2.840.113549.1.1.1"; }
        else if (label == "keytype/7") { type = 7; key.oid = "1.2.840.113549.1.1.1"; }
        else if (label == "group/11") { type = CRYPT_OID_INFO_OID_KEY; key.oid = "1.2.840.113549.1.1.1"; group = 11; }
        else if (label == "group/wrong") { type = CRYPT_OID_INFO_OID_KEY; key.oid = "1.2.840.113549.1.1.1"; group = 1; }
        else {
            ADD_FAILURE() << "unparsed probe label " << label;
            continue;
        }
        const OidFindResult r = find_oid_info(table, type, key, group);
        if (want.rfind("null", 0) == 0) {
            EXPECT_FALSE(r.index.has_value()) << file << " " << label;
            EXPECT_EQ(r.invalid_key_type, want == "null err=2147942487") << file << " " << label;
        } else {
            ASSERT_TRUE(r.index.has_value()) << file << " " << label << " want " << want;
            EXPECT_EQ(std::to_string(*r.index), want) << file << " " << label;
        }
        ++checked;
    }
    EXPECT_GT(checked, 5000u);
}

}  // namespace

TEST(Crypt32OidInfo, MatchesWindowsX86) { replay("crypt_oid_info_probe32.expected"); }
TEST(Crypt32OidInfo, MatchesWindowsX64) { replay("crypt_oid_info_probe64.expected"); }

TEST(Crypt32OidInfo, RegisteredKeyNames) {
    auto k = parse_registered_key("1.3.6.1.4.1.311.10.3.37!7");
    ASSERT_TRUE(k);
    EXPECT_EQ(k->first, "1.3.6.1.4.1.311.10.3.37");
    EXPECT_EQ(k->second, 7u);
    EXPECT_FALSE(parse_registered_key("1.2.3"));
    EXPECT_FALSE(parse_registered_key("1.2.3!x"));
    EXPECT_FALSE(parse_registered_key("!7"));
}

TEST(Crypt32OidInfo, RegisteredBeforeFlagGoesFirst) {
    RegisteredOidInfo before{{6, "1.2.3.4", u"Before", 0, {}, u"", u""}, CRYPT_INSTALL_OID_INFO_BEFORE_FLAG};
    RegisteredOidInfo after{{6, "1.2.3.5", u"After", 0, {}, u"", u""}, 0};
    const auto table = oid_info_table({after, before});
    EXPECT_EQ(table.front().oid, "1.2.3.4");
    EXPECT_EQ(table[1 + builtin_main_count()].oid, "1.2.3.5");
}
