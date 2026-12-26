// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_wmi_path.cpp
/// @brief WbemDefPath's path model (winapi/com/ole32/wmi_path.hpp) replayed
///        against the Windows 11 recording of tools/oracle_probe/wmi_path_probe.c
///        (tests/oracle_data/wmi_path_probe.expected, "path matrix"): for
///        every path and SetText mode, the HRESULT, and for the
///        WBEMPATH_CREATE_ACCEPT_ALL dumps GetInfo, every GetText flag,
///        GetServer, the namespaces, the class and the key list text. The
///        IWbemStatusCodeText table is checked against the same file.

#include <gtest/gtest.h>

#include "winapi/com/ole32/wmi_path.hpp"
#include "winapi/com/ole32/wmi_utilities.hpp"

#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

using namespace vitreo;
namespace wp = vitreo::winapi::wmi_path;

namespace {

std::vector<std::string> oracle_lines() {
    std::ifstream in(std::filesystem::path(VITREO_ORACLE_PROBE_DIR) / "wmi_path_probe.expected");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

/// The probe's pw() quoting back to text.
std::u16string unquote(const std::string& q) {
    std::u16string out;
    for (usize i = 1; i + 1 < q.size(); ++i) {
        if (q[i] == '\\') {
            if (q[i + 1] == 'u') {
                out.push_back(static_cast<char16_t>(std::stoul(q.substr(i + 2, 4), nullptr, 16)));
                i += 5;
            } else {
                out.push_back(static_cast<unsigned char>(q[++i]));
            }
        } else {
            out.push_back(static_cast<unsigned char>(q[i]));
        }
    }
    return out;
}

std::string quote(const std::u16string& s) {
    std::string out = "\"";
    for (char16_t c : s) {
        if (c == u'"' || c == u'\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        }
    }
    return out + "\"";
}

const std::string kQ = R"(("(?:[^"\\]|\\.)*"))";

}  // namespace

TEST(WmiPath, MatchesTheWindowsRecording) {
    const auto lines = oracle_lines();
    ASSERT_FALSE(lines.empty());
    const std::regex set_text(R"(^  SetText\(0x([0-9a-f]+), )" + kQ + R"(\) hr=0x([0-9a-f]{8})$)");
    const std::regex info(R"(^    GetInfo hr=0x([0-9a-f]{8}) 0x([0-9a-f]+)$)");
    const std::regex text(R"(^    GetText\(0x([0-9a-f]+)\) size hr=0x([0-9a-f]{8}) len=\d+(?: -> hr=0x[0-9a-f]{8} n=\d+ )" +
                          kQ + R"()?)");
    const std::regex server(R"(^    GetServer size hr=0x([0-9a-f]{8}) len=\d+(?: -> hr=0x[0-9a-f]{8} n=\d+ )" + kQ + R"()?$)");
    const std::regex klist(R"(^     kl\.GetText\(([0-2])\) size hr=0x[0-9a-f]{8} len=\d+ -> hr=0x[0-9a-f]{8} n=\d+ )" + kQ + "$");
    bool in_matrix = false;
    std::optional<wp::Path> path;
    usize cases = 0, checks = 0;
    for (const auto& line : lines) {
        if (line == "== path matrix") in_matrix = true;
        else if (line.rfind("== ", 0) == 0) in_matrix = false;
        if (!in_matrix) continue;
        std::smatch mt;
        if (std::regex_match(line, mt, set_text)) {
            const u32 mode = static_cast<u32>(std::stoul(mt[1], nullptr, 16));
            const std::u16string input = unquote(mt[2]);
            path.emplace();
            const u32 hr = path->set_text(mode, input.c_str());
            EXPECT_EQ(hr, std::stoul(mt[3], nullptr, 16)) << line;
            if (hr != wp::kOk) path.reset();
            ++cases;
            continue;
        }
        if (!path) continue;
        if (std::regex_match(line, mt, info)) {
            u64 got = 0;
            (void)path->get_info(0, got);
            EXPECT_EQ(got, std::stoull(mt[2], nullptr, 16)) << line;
            ++checks;
        } else if (std::regex_search(line, mt, text)) {
            std::u16string got;
            const u32 hr = path->get_text(static_cast<i32>(std::stoul(mt[1], nullptr, 16)), got);
            EXPECT_EQ(hr, std::stoul(mt[2], nullptr, 16)) << line;
            if (hr == wp::kOk && mt[3].matched) EXPECT_EQ(quote(got), mt[3].str()) << line;
            ++checks;
        } else if (std::regex_match(line, mt, server)) {
            std::u16string got;
            const u32 hr = path->get_server(got);
            EXPECT_EQ(hr, std::stoul(mt[1], nullptr, 16)) << line;
            if (hr == wp::kOk) EXPECT_EQ(quote(got), mt[2].str()) << line;
            ++checks;
        } else if (std::regex_match(line, mt, klist)) {
            const auto scope = path->last_scope();
            ASSERT_NE(scope, nullptr) << line;
            std::u16string got;
            EXPECT_EQ(wp::scope_keys_text(*scope, std::stoi(mt[1]), got), wp::kOk);
            EXPECT_EQ(quote(got), mt[2].str()) << line;
            ++checks;
        }
    }
    EXPECT_GT(cases, 1000u);
    EXPECT_GE(checks, 4131u);  // every check line of the recording
}

TEST(WmiPath, StatusTextsMatchTheWindowsRecording) {
    const std::regex msg("^  msg ([0-9a-f]{8}) " + kQ + "$");
    usize checked = 0;
    for (const auto& line : oracle_lines()) {
        std::smatch mt;
        if (!std::regex_match(line, mt, msg)) continue;
        const u32 code = static_cast<u32>(std::stoul(mt[1], nullptr, 16));
        const bool wmi_range = (code >= 0x00040001u && code <= 0x000400FFu) ||
                               (code >= 0x80041000u && code <= 0x80046FFFu);
        if (!wmi_range) continue;  // the system message table's
        const auto got = vitreo::winapi::wmi_status_message(code);
        ASSERT_TRUE(got) << line;
        EXPECT_EQ(quote(*got + u" "), mt[2].str()) << line;
        ++checked;
    }
    EXPECT_EQ(checked, 220u);
    EXPECT_EQ(vitreo::winapi::wmi_facility_name(0x80041001u), u"WMI");
    EXPECT_EQ(vitreo::winapi::wmi_facility_name(0x80041FFFu), u"Interface");
    EXPECT_EQ(vitreo::winapi::wmi_facility_name(0x80070005u), u"Win32");
    EXPECT_EQ(vitreo::winapi::wmi_facility_name(0xDEADBEEFu), u"General");
    EXPECT_FALSE(vitreo::winapi::wmi_status_message(0x80041FFFu));
}
