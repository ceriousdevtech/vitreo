// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_inbox_components.cpp
/// @brief The on-demand install of Microsoft's own system DLLs accepts only
///        the recorded file (winapi/system/ntdll/loader/inbox_components.hpp).
///        The download itself is not exercised here.

#include <gtest/gtest.h>

#include "winapi/system/ntdll/loader/burn_bundle.hpp"
#include "winapi/system/ntdll/loader/inbox_components.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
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

/// A Burn installer: an image of one section, ".wixburn", with the header the
/// engine reads, then the user interface's container, a signature and the
/// payload's container.
std::vector<u8> burn_bundle(const std::vector<u8>& interface, const std::vector<u8>& payload) {
    constexpr u32 kPe = 0x40, kOptionalHeader = 0xF0, kSection = 0x200, kEngine = 0x400;
    std::vector<u8> image(kEngine);
    const auto put = [&](u32 at, u32 value) { std::memcpy(image.data() + at, &value, 4); };
    image[0] = 'M';
    image[1] = 'Z';
    put(0x3C, kPe);
    put(kPe, 0x00004550);
    put(kPe + 4, 0x00018664);                    // x64, one section
    put(kPe + 20, 0x00220000 | kOptionalHeader);
    const u32 section = kPe + 24 + kOptionalHeader;
    std::memcpy(image.data() + section, ".wixburn", 8);
    put(section + 16, 0x200);                    // SizeOfRawData
    put(section + 20, kSection);                 // PointerToRawData
    const u32 signature = kEngine + static_cast<u32>(interface.size());
    const u32 fields[] = {0x00F14300, 2, 0, 0, 0, 0, kEngine, 0, signature, 16, 1, 2,
                          static_cast<u32>(interface.size()), static_cast<u32>(payload.size())};
    for (u32 i = 0; i < std::size(fields); ++i) put(kSection + 4 * i, fields[i]);
    image.insert(image.end(), interface.begin(), interface.end());
    image.insert(image.end(), 16, u8{0xEE});     // the signature
    image.insert(image.end(), payload.begin(), payload.end());
    return image;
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

// Learn, "Microsoft Visual C++ Redistributable": a program built with Visual
// Studio 2015 or later needs these; the 32-bit compiler has no
// vcruntime140_1.dll.
TEST(InboxComponents, TheVisualCppRuntimeIsKnownForBothBitnesses) {
    for (const bool is_64bit : {false, true}) {
        const InboxComponent* c = find_inbox_component("MSVCP140.dll", is_64bit);
        ASSERT_NE(c, nullptr);
        EXPECT_EQ(c->archive, InboxArchive::BurnBundle);
        const auto package = inbox_package_components(*c);
        EXPECT_EQ(package.size(), is_64bit ? 26u : 25u);
        for (const InboxComponent* file : package) {
            EXPECT_EQ(file->url.rfind("https://download.visualstudio.microsoft.com/", 0), 0u);
            EXPECT_EQ(file->is_64bit, is_64bit);
            EXPECT_EQ(file->sha256.size(), 64u);
            EXPECT_EQ(file->archive_sha256.size(), 64u);
            EXPECT_TRUE(file->directory.empty());
            EXPECT_EQ(file->inner_member,
                      std::string(file->dll) + (is_64bit ? "_amd64" : "_x86"));
        }
        for (const char* dll : {"vcruntime140.dll", "concrt140.dll", "msvcp140_1.dll",
                                "vcomp140.dll", "vccorlib140.dll", "mfc140u.dll"}) {
            EXPECT_NE(find_inbox_component(dll, is_64bit), nullptr) << dll;
        }
        EXPECT_EQ(find_inbox_component("vcruntime140_1.dll", is_64bit) != nullptr, is_64bit);
    }
}

TEST(InboxComponents, ABurnInstallersCabinetsAreFoundAroundItsSignature) {
    const std::vector<u8> interface = stored_cabinet("u0", {1, 2, 3});
    const std::vector<u8> payload = stored_cabinet("a0", {4, 5, 6, 7});
    const std::vector<u8> bundle = burn_bundle(interface, payload);
    const auto containers = burn_containers(bundle);
    ASSERT_EQ(containers.size(), 2u);
    EXPECT_TRUE(std::equal(containers[0].begin(), containers[0].end(), interface.begin(),
                           interface.end()));
    EXPECT_TRUE(std::equal(containers[1].begin(), containers[1].end(), payload.begin(),
                           payload.end()));

    // A file cut short anywhere has no containers, and nothing past its end
    // is read.
    for (usize size = 0; size < bundle.size(); size += 7) {
        const std::vector<u8> cut(bundle.begin(), bundle.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT_TRUE(burn_containers(cut).empty()) << size;
    }
    std::vector<u8> other = bundle;
    other[0x200] ^= 0xFF;   // the magic number
    EXPECT_TRUE(burn_containers(other).empty());
}

TEST(InboxComponents, AnInstallerIsAcceptedOnlyWithItsRecordedDigest) {
    const InboxComponent* c = find_inbox_component("vcruntime140.dll", true);
    ASSERT_NE(c, nullptr);
    std::string why;
    const std::vector<u8> forged = burn_bundle(
        stored_cabinet("u0", {1}),
        stored_cabinet(std::string(c->member),
                       stored_cabinet(std::string(c->inner_member), {'M', 'Z', 1, 2})));
    EXPECT_FALSE(extract_inbox_component(*c, forged, why));
    EXPECT_EQ(why, "the download's SHA-256 is not the recorded one");

    // Without a pinned download the file's own digest decides.
    InboxComponent loose = *c;
    loose.archive_sha256 = {};
    EXPECT_FALSE(extract_inbox_component(loose, forged, why));
    EXPECT_EQ(why, "the file's SHA-256 is not the recorded one");
    loose.member = "a9";
    EXPECT_FALSE(extract_inbox_component(loose, forged, why));
    EXPECT_NE(why.find("no usable member a9"), std::string::npos);
    const std::vector<u8> html = {'<', 'h', 't', 'm', 'l', '>'};
    EXPECT_FALSE(extract_inbox_component(loose, html, why));
    EXPECT_EQ(why, "the download is not an installer with cabinets");
}

// With Microsoft's installers at hand (VITREO_VC_REDIST_DIR names the
// directory of VC_redist.x64.exe and VC_redist.x86.exe), every recorded file
// comes out of them.
TEST(InboxComponents, EveryRuntimeFileComesOutOfTheInstaller) {
    const char* directory = std::getenv("VITREO_VC_REDIST_DIR");
    if (directory == nullptr) GTEST_SKIP() << "VITREO_VC_REDIST_DIR is not set";
    for (const bool is_64bit : {false, true}) {
        const std::string path =
            std::string(directory) + (is_64bit ? "/VC_redist.x64.exe" : "/VC_redist.x86.exe");
        std::ifstream file(path, std::ios::binary);
        ASSERT_TRUE(file) << path;
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(file)),
                                    std::istreambuf_iterator<char>());
        const InboxComponent* runtime = find_inbox_component("vcruntime140.dll", is_64bit);
        ASSERT_NE(runtime, nullptr);
        for (const InboxComponent* c : inbox_package_components(*runtime)) {
            std::string why;
            EXPECT_TRUE(extract_inbox_component(*c, bytes, why)) << c->dll << ": " << why;
        }
    }
}
