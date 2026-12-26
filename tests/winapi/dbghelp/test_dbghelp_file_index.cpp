// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_dbghelp_file_index.cpp
/// @brief SymSrvGetFileIndexInfo's image parsing against Windows: the
///        tests/oracle_data chrome_delayload_tiny*.dll images and the ssi_*
///        lines of chrome_delayload_probe.{x64,x86}.expected.

#include "winapi/system/dbghelp/dbghelp_file_index.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi::dbghelp;

namespace {

std::string oracle_path(const std::string& name) {
    return std::string(VITREO_ORACLE_PROBE_DIR) + "/" + name;
}

std::vector<u8> file_bytes(const std::string& name) {
    std::ifstream in(oracle_path(name), std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// tag -> the rest of the line.
std::map<std::string, std::string> expected(const std::string& file) {
    std::map<std::string, std::string> out;
    std::ifstream in(oracle_path(file));
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find_first_of("= ");
        if (eq != std::string::npos) out.emplace(line.substr(0, eq), line.substr(eq + 1));
    }
    return out;
}

FileReadAt reader(const std::vector<u8>& bytes) {
    return [&bytes](u64 offset, std::span<u8> out) {
        if (offset > bytes.size() || out.size() > bytes.size() - offset) return false;
        std::memcpy(out.data(), bytes.data() + offset, out.size());
        return true;
    };
}

std::string describe(bool ok, const FileIndexInfo& i) {
    // Same shape as the probe's SSI_SHOW line after "<tag>=".
    char buf[256];
    u32 guid0 = 0;
    std::memcpy(&guid0, i.guid.data(), 4);
    std::snprintf(buf, sizeof buf, "%d err=%u stripped=%u ts=0x%x size=0x%x sig=0x%x age=%u guid=%08x",
                  ok ? 1 : 0, ok ? 0u : 193u, i.stripped ? 1u : 0u, i.timestamp, i.size, i.sig,
                  i.age, guid0);
    return buf;
}

struct Case {
    const char* expected_file;
    const char* tiny;
    const char* strip;
};

class FileIndexOracle : public ::testing::TestWithParam<Case> {};

TEST_P(FileIndexOracle, TinyImageMatchesWindows) {
    const auto exp = expected(GetParam().expected_file);
    const std::vector<u8> bytes = file_bytes(GetParam().tiny);
    ASSERT_FALSE(bytes.empty());
    FileIndexInfo info;
    const bool ok = read_file_index(reader(bytes), bytes.size(), info);
    EXPECT_EQ(describe(ok, info), exp.at("ssi_tiny"));
    EXPECT_EQ(info.pdbfile, "C:\\build\\out\\tiny_symbols.pdb");  // ssi_tiny_names pdb=[...]
    EXPECT_NE(exp.at("ssi_tiny_names").find("pdb=[" + info.pdbfile + "]"), std::string::npos);
    EXPECT_TRUE(info.dbgfile.empty());
    u32 g[4];
    std::memcpy(g, info.guid.data(), 16);
    char guid[64];
    std::snprintf(guid, sizeof guid, "%08x-%08x-%08x-%08x", g[0], g[1], g[2], g[3]);
    EXPECT_EQ(guid, exp.at("ssi_tiny_guid"));
}

TEST_P(FileIndexOracle, DebugStrippedImageIsBadFormatWithFieldsFilled) {
    const auto exp = expected(GetParam().expected_file);
    const std::vector<u8> bytes = file_bytes(GetParam().strip);
    ASSERT_FALSE(bytes.empty());
    FileIndexInfo info;
    const bool ok = read_file_index(reader(bytes), bytes.size(), info);
    EXPECT_EQ(describe(ok, info), exp.at("ssi_tinystrip"));
}

TEST_P(FileIndexOracle, NonImageIsBadFormatAndZero) {
    const auto exp = expected(GetParam().expected_file);
    const std::string text = "; for 16-bit app support\r\n[fonts]\r\n[extensions]\r\n";
    const std::vector<u8> bytes(text.begin(), text.end());
    FileIndexInfo info;
    const bool ok = read_file_index(reader(bytes), bytes.size(), info);
    EXPECT_EQ(describe(ok, info), exp.at("ssi_txt"));
    EXPECT_EQ(exp.at("ssi_txt_names"), "file=[win.ini] dbg=[] pdb=[]");
}

INSTANTIATE_TEST_SUITE_P(
    Bitness, FileIndexOracle,
    ::testing::Values(Case{"chrome_delayload_probe.x64.expected", "chrome_delayload_tiny64.dll",
                           "chrome_delayload_tinystrip64.dll"},
                      Case{"chrome_delayload_probe.x86.expected", "chrome_delayload_tiny32.dll",
                           "chrome_delayload_tinystrip32.dll"}));

TEST(FileIndexEncoding, WideLayoutPutsEachFieldAtItsOffset) {
    FileIndexInfo info;
    info.stripped = true;
    info.timestamp = 0x11223344;
    info.size = 0x4000;
    info.pdbfile = "C:\\x\\a.pdb";
    info.dbgfile = "a.dbg";
    for (u8 i = 0; i < 16; ++i) info.guid[i] = static_cast<u8>(i + 1);
    info.sig = 0x55;
    info.age = 3;
    const auto w = encode_index_info(info, "a.dll", true);
    ASSERT_EQ(w.size(), kIndexInfoWSize);
    const auto u32_at = [&](const std::vector<u8>& b, usize o) {
        u32 v;
        std::memcpy(&v, b.data() + o, 4);
        return v;
    };
    EXPECT_EQ(u32_at(w, 0), kIndexInfoWSize);
    EXPECT_EQ(w[4], 'a');
    EXPECT_EQ(w[5], 0);
    EXPECT_EQ(u32_at(w, 528), 1u);
    EXPECT_EQ(u32_at(w, 532), 0x11223344u);
    EXPECT_EQ(u32_at(w, 536), 0x4000u);
    EXPECT_EQ(w[540], 'a');
    EXPECT_EQ(w[1062], 'C');
    EXPECT_EQ(w[1584], 1);
    EXPECT_EQ(u32_at(w, 1600), 0x55u);
    EXPECT_EQ(u32_at(w, 1604), 3u);

    const auto a = encode_index_info(info, "a.dll", false);
    ASSERT_EQ(a.size(), kIndexInfoASize);
    EXPECT_EQ(u32_at(a, 0), kIndexInfoASize);
    EXPECT_EQ(u32_at(a, 268), 1u);
    EXPECT_EQ(u32_at(a, 276), 0x4000u);
    EXPECT_EQ(a[280], 'a');
    EXPECT_EQ(a[541], 'C');
    EXPECT_EQ(a[804], 1);
    EXPECT_EQ(u32_at(a, 824), 3u);
}

TEST(FileIndexEncoding, FileFieldIsTheLastPathComponent) {
    EXPECT_EQ(file_name_part("C:\\Windows\\win.ini"), "win.ini");
    EXPECT_EQ(file_name_part("tiny64.dll"), "tiny64.dll");
    EXPECT_EQ(file_name_part("C:a.dll"), "a.dll");
}

}  // namespace
