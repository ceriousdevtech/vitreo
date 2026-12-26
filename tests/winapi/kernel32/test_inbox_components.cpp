// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_inbox_components.cpp
/// @brief The on-demand install of Microsoft's own system DLLs accepts only
///        the recorded file (winapi/system/ntdll/loader/inbox_components.hpp).
///        The download itself is not exercised here.

#include <gtest/gtest.h>

#include "winapi/system/ntdll/loader/inbox_components.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

void put16(std::vector<u8>& out, u16 v) {
    out.push_back(static_cast<u8>(v));
    out.push_back(static_cast<u8>(v >> 8));
}
void put32(std::vector<u8>& out, u32 v) {
    put16(out, static_cast<u16>(v));
    put16(out, static_cast<u16>(v >> 16));
}

/// A one-file, uncompressed cabinet ([MS-CAB]: CFHEADER, CFFOLDER, CFFILE,
/// CFDATA with a zero checksum, which means "not checked").
std::vector<u8> stored_cabinet(const std::string& name, const std::vector<u8>& data) {
    const u32 header = 36, folder = 8;
    const u32 file = 16 + static_cast<u32>(name.size()) + 1;
    const u32 block = 8 + static_cast<u32>(data.size());
    std::vector<u8> cab;
    cab.insert(cab.end(), {'M', 'S', 'C', 'F'});
    put32(cab, 0);
    put32(cab, header + folder + file + block);   // cbCabinet
    put32(cab, 0);
    put32(cab, header + folder);                  // coffFiles
    put32(cab, 0);
    cab.push_back(3);                             // versionMinor
    cab.push_back(1);                             // versionMajor
    put16(cab, 1);                                // cFolders
    put16(cab, 1);                                // cFiles
    put16(cab, 0);                                // flags
    put16(cab, 0x1234);                           // setID
    put16(cab, 0);                                // iCabinet
    put32(cab, header + folder + file);           // CFFOLDER.coffCabStart
    put16(cab, 1);                                // cCFData
    put16(cab, 0);                                // typeCompress: none
    put32(cab, static_cast<u32>(data.size()));    // CFFILE.cbFile
    put32(cab, 0);                                // uoffFolderStart
    put16(cab, 0);                                // iFolder
    put16(cab, 0);                                // date
    put16(cab, 0);                                // time
    put16(cab, 0x20);                             // attribs
    cab.insert(cab.end(), name.begin(), name.end());
    cab.push_back(0);
    put32(cab, 0);                                // CFDATA.csum
    put16(cab, static_cast<u16>(data.size()));    // cbData
    put16(cab, static_cast<u16>(data.size()));    // cbUncomp
    cab.insert(cab.end(), data.begin(), data.end());
    return cab;
}

}  // namespace

TEST(InboxComponents, KnownByNameAndBitness) {
    const InboxComponent* x86 = find_inbox_component("D3DCompiler_47.dll", false);
    const InboxComponent* x64 = find_inbox_component("d3dcompiler_47.DLL", true);
    ASSERT_NE(x86, nullptr);
    ASSERT_NE(x64, nullptr);
    EXPECT_NE(x86, x64);
    EXPECT_FALSE(x86->is_64bit);
    EXPECT_TRUE(x64->is_64bit);
    EXPECT_EQ(find_inbox_component("d3dcompiler_46.dll", false), nullptr);
    EXPECT_EQ(find_inbox_component("kernel32.dll", true), nullptr);
    EXPECT_EQ(find_inbox_component("", false), nullptr);
}

TEST(InboxComponents, EveryEntryNamesAMicrosoftDownloadAndAFullDigest) {
    for (const bool is_64bit : {false, true}) {
        const InboxComponent* c = find_inbox_component("d3dcompiler_47.dll", is_64bit);
        ASSERT_NE(c, nullptr);
        EXPECT_EQ(c->url.rfind("https://download.microsoft.com/", 0), 0u);
        EXPECT_EQ(c->sha256.size(), 64u);
        EXPECT_EQ(c->sha256.find_first_not_of("0123456789abcdef"), std::string_view::npos);
        EXPECT_FALSE(c->member.empty());
    }
}

TEST(InboxComponents, OnlyTheRecordedFileIsAccepted) {
    const InboxComponent* c = find_inbox_component("d3dcompiler_47.dll", false);
    ASSERT_NE(c, nullptr);
    std::string why;

    // Not a cabinet at all (an HTML error page, say).
    const std::vector<u8> html = {'<', 'h', 't', 'm', 'l', '>'};
    EXPECT_FALSE(extract_inbox_component(*c, html, why));
    EXPECT_EQ(why, "the download is not a cabinet");
    EXPECT_FALSE(extract_inbox_component(*c, {}, why));

    // A cabinet without the member.
    const std::vector<u8> other = stored_cabinet("something-else", {1, 2, 3});
    why.clear();
    EXPECT_FALSE(extract_inbox_component(*c, other, why));
    EXPECT_NE(why.find("no usable member"), std::string::npos);

    // The member is there, but it is not the recorded file.
    const std::vector<u8> forged =
        stored_cabinet(std::string(c->member), {'M', 'Z', 0x90, 0x00, 1, 2, 3, 4});
    why.clear();
    EXPECT_FALSE(extract_inbox_component(*c, forged, why));
    EXPECT_EQ(why, "the file's SHA-256 is not the recorded one");
}

// The .NET Framework 4.8's files are the 4.8 component's (inbox_netfx.hpp),
// not separate entries.
TEST(InboxComponents, NetFrameworkFilesAreNotSeparateEntries) {
    EXPECT_EQ(find_inbox_component_at_path(
                  "C:\\Windows\\Microsoft.NET\\Framework64\\v4.0.30319\\wminet_utils.dll"),
              nullptr);
    EXPECT_EQ(find_inbox_component("ucrtbase_clr0400.dll", true), nullptr);
    EXPECT_EQ(find_inbox_component("vcruntime140_clr0400.dll", false), nullptr);
    EXPECT_EQ(inbox_package_components(*find_inbox_component("d3dcompiler_47.dll", true)).size(),
              1u);
}
