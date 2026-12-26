/// @file test_case_domains.cpp
/// @brief Replays tools/oracle_probe/case_domains_probe{32,64}.expected
///        against the shared folds.
///
/// Each pair row names two strings (label "u00e4_u00c4" is L"\u00e4x" and
/// L"\u00c4X"; "ascii_ax_AX" is L"ax" and L"AX"). Registry key and value
/// names and environment names must match exactly when ordinal_iequals
/// does; window classes, FindWindow class and title, and global and local
/// atoms exactly when ascii_iequals does; "ordinal1" is CompareStringOrdinal
/// with bIgnoreCase=TRUE, CSTR_EQUAL (2) plus the sign of ordinal_icompare.

#include <gtest/gtest.h>
#include <vitreo/case_fold.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;

namespace {

std::u16string probe_operand(const std::string& token, char16_t suffix) {
    std::u16string out;
    if (token.size() == 5 && token[0] == 'u') {
        out.push_back(static_cast<char16_t>(std::stoul(token.substr(1), nullptr, 16)));
    } else {
        for (char c : token) out.push_back(static_cast<char16_t>(c));
    }
    out.push_back(suffix);
    return out;
}

std::pair<std::u16string, std::u16string> probe_pair(const std::string& label) {
    std::vector<std::string> parts;
    std::stringstream in(label);
    for (std::string part; std::getline(in, part, '_');) parts.push_back(part);
    if (parts.size() == 3 && parts[0] == "ascii") {
        return {std::u16string(parts[1].begin(), parts[1].end()), std::u16string(parts[2].begin(), parts[2].end())};
    }
    return {probe_operand(parts.at(0), u'x'), probe_operand(parts.at(1), u'X')};
}

int replay(const char* file) {
    const auto path = std::filesystem::path(__FILE__).parent_path() / "../oracle_data" / file;
    std::ifstream in(path);
    EXPECT_TRUE(in.is_open()) << path;
    int rows = 0;
    for (std::string line; std::getline(in, line);) {
        std::istringstream fields(line);
        std::string label, direction;
        fields >> label >> direction;
        if (direction != "a->b" && direction != "b->a") continue;
        auto [a, b] = probe_pair(label);
        if (direction == "b->a") std::swap(a, b);
        std::map<std::string, int> got;
        for (std::string kv; fields >> kv;) got[kv.substr(0, kv.find('='))] = std::stoi(kv.substr(kv.find('=') + 1));
        const int ordinal = ordinal_iequals(a, b) ? 1 : 0;
        const int ascii = ascii_iequals(a, b) ? 1 : 0;
        for (const char* domain : {"reg_key", "reg_value", "env"}) {
            EXPECT_EQ(got.at(domain), ordinal) << file << ": " << line << " (" << domain << ")";
        }
        for (const char* domain : {"class", "findwindow_class", "findwindow_title", "global_atom", "local_atom"}) {
            EXPECT_EQ(got.at(domain), ascii) << file << ": " << line << " (" << domain << ")";
        }
        const int order = ordinal_icompare(a, b);
        EXPECT_EQ(got.at("ordinal1"), order < 0 ? 1 : (order > 0 ? 3 : 2)) << file << ": " << line;
        ++rows;
    }
    return rows;
}

}  // namespace

TEST(CaseDomains, Replay64) { EXPECT_EQ(replay("case_domains_probe64.expected"), 36); }

TEST(CaseDomains, Replay32) { EXPECT_EQ(replay("case_domains_probe32.expected"), 36); }

TEST(CaseDomains, WideOverloadsMatchUtf16) {
    EXPECT_TRUE(ordinal_iequals(std::wstring_view(L"\u00E4x"), std::wstring_view(L"\u00C4X")));
    EXPECT_FALSE(ordinal_iequals(std::wstring_view(L"\u03C2x"), std::wstring_view(L"\u03A3X")));
    EXPECT_EQ(rtl_upcase(std::wstring_view(L"\u00E4\U0001F600")), L"\u00C4\U0001F600");
}

TEST(CaseDomains, OrdinalLowerKeyIsAnOrdinalIequalsClass) {
    EXPECT_EQ(ordinal_lower_key(L"HKEY_Local_Machine\\\u00E4x"), L"hkey_local_machine\\\u00C4x");
    EXPECT_EQ(ordinal_lower_key(L"\u00C4X"), ordinal_lower_key(L"\u00E4x"));
    EXPECT_NE(ordinal_lower_key(L"\u00B5x"), ordinal_lower_key(L"\u039CX"));
    // The key's ASCII lowering is sound only if no non-ASCII unit upcases into ASCII.
    for (unsigned c = 0x80; c <= 0xFFFF; ++c) {
        EXPECT_GE(static_cast<unsigned>(rtl_upcase(static_cast<char16_t>(c))), 0x80u) << std::hex << c;
    }
}
