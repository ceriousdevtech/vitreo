// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_icu_modules.cpp
/// @brief icu.dll / icuuc.dll / icuin.dll publish exactly Windows' export
///        tables (tools/oracle_probe/icu_exports/*.exports, measured on
///        winoracle), forwarding to Microsoft's NuGet ICU 72 build, and the
///        NuGet package is read and verified correctly
///        (winapi/system/icu, ntdll/loader/inbox_components, core/compression/zip).

#include <gtest/gtest.h>

#include "core/compression/zip.hpp"
#include "winapi/system/icu/icu.hpp"
#include "winapi/system/ntdll/loader/inbox_components.hpp"

#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;

namespace {

struct MeasuredExport {
    u16 ordinal;
    std::string forwarder;
};

/// ordinal / forwarder by name, from a measured table.
std::map<std::string, MeasuredExport> measured(const char* dll) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/icu_exports/" + dll +
                     ".exports");
    std::map<std::string, MeasuredExport> out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream fields(line);
        std::string ordinal, name, forwarder;
        std::getline(fields, ordinal, '\t');
        std::getline(fields, name, '\t');
        std::getline(fields, forwarder, '\t');
        out[name] = {static_cast<u16>(std::stoi(ordinal)), forwarder};
    }
    return out;
}

/// The NuGet placement table: name -> icuuc72 / icuin72.
std::map<std::string, std::string> placement() {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) +
                     "/tests/oracle_data/icu_exports/nuget72_placement.tsv");
    std::map<std::string, std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto tab = line.find('\t');
        out[line.substr(0, tab)] = line.substr(tab + 1);
    }
    return out;
}

/// Every export of @p e: name -> (ordinal, forwarder or "").
std::map<std::string, MeasuredExport> published(const DllExports& e) {
    std::map<std::string, MeasuredExport> out;
    for (const auto& entry : e.entries) {
        EXPECT_TRUE(out.emplace(entry.name, MeasuredExport{entry.ordinal, ""}).second)
            << entry.name;
    }
    for (const auto& f : e.forwarders) {
        EXPECT_TRUE(out.emplace(f.name, MeasuredExport{f.ordinal, f.target}).second) << f.name;
    }
    return out;
}

}  // namespace

TEST(IcuModules, IcuDllHasWindowsNamesAndOrdinals) {
    const auto windows = measured("icu");
    ASSERT_EQ(windows.size(), 1059u);
    const auto ours = published(create_icu_exports());
    ASSERT_EQ(ours.size(), windows.size());
    const auto nuget = placement();
    usize code = 0;
    for (const auto& [name, w] : windows) {
        const auto it = ours.find(name);
        ASSERT_NE(it, ours.end()) << name;
        EXPECT_EQ(it->second.ordinal, w.ordinal) << name;
        EXPECT_TRUE(w.forwarder.empty()) << name;   // all code on Windows
        const auto n = nuget.find(name);
        if (n == nuget.end()) {
            EXPECT_TRUE(it->second.forwarder.empty()) << name;
            ++code;
        } else {
            EXPECT_EQ(it->second.forwarder, n->second + "." + name + "_72");
        }
    }
    EXPECT_EQ(code, 6u);
}

TEST(IcuModules, WindowsOnlyExportsHaveTheMeasuredStackSizes) {
    // x86 `ret N` of Windows' icu.dll export bodies.
    const std::map<std::string, u16> bytes = {
        {"CloseDefaultICUGroupingLetters", 8}, {"GetDefaultICUGroupingLetters", 12},
        {"GetICUGroupingLetter", 16},           {"SortCloseHandle", 4},
        {"SortGetHandle", 12},                  {"SortGetSearchKey", 24},
    };
    const DllExports e = create_icu_exports();
    ASSERT_EQ(e.entries.size(), bytes.size());
    for (const auto& entry : e.entries) {
        const auto it = bytes.find(entry.name);
        ASSERT_NE(it, bytes.end()) << entry.name;
        EXPECT_EQ(entry.stdcall_bytes, it->second) << entry.name;
    }
}

TEST(IcuModules, IcuucAndIcuinForwardToIcuLikeWindows) {
    for (const char* dll : {"icuuc", "icuin"}) {
        const auto windows = measured(dll);
        const DllExports e = std::string(dll) == "icuuc" ? create_icuuc_exports()
                                                          : create_icuin_exports();
        EXPECT_TRUE(e.entries.empty());
        const auto ours = published(e);
        EXPECT_EQ(ours.size(), windows.size()) << dll;
        for (const auto& [name, w] : windows) {
            const auto it = ours.find(name);
            ASSERT_NE(it, ours.end()) << dll << "!" << name;
            EXPECT_EQ(it->second.ordinal, w.ordinal) << name;
            EXPECT_EQ(it->second.forwarder, w.forwarder) << name;   // "icu.<name>"
        }
    }
    EXPECT_EQ(measured("icuuc").size(), 542u);
    EXPECT_EQ(measured("icuin").size(), 416u);
}

TEST(IcuModules, NuGetComponentsBothBitnessesFromOnePackageEach) {
    for (const bool is_64bit : {false, true}) {
        const InboxComponent* uc = find_inbox_component("ICUUC72.dll", is_64bit);
        ASSERT_NE(uc, nullptr);
        EXPECT_EQ(uc->archive, InboxArchive::Zip);
        EXPECT_EQ(uc->url.rfind("https://api.nuget.org/v3-flatcontainer/microsoft.icu.icu4c."
                                "runtime.win-",
                                0),
                  0u);
        EXPECT_NE(uc->url.find(is_64bit ? "win-x64" : "win-x86"), std::string_view::npos);
        const auto package = inbox_package_components(*uc);
        std::set<std::string> names;
        for (const InboxComponent* c : package) {
            names.insert(std::string(c->dll));
            EXPECT_EQ(c->is_64bit, is_64bit);
            EXPECT_EQ(c->sha256.size(), 64u);
            EXPECT_EQ(c->member, std::string("runtimes/win-") + (is_64bit ? "x64" : "x86") +
                                     "/native/" + std::string(c->dll));
        }
        EXPECT_EQ(names, (std::set<std::string>{"icudt72.dll", "icuin72.dll", "icuuc72.dll"}));
    }
    // icu.dll itself is Vitreo's module, never downloaded.
    EXPECT_EQ(find_inbox_component("icu.dll", true), nullptr);
    EXPECT_EQ(find_inbox_component("icuuc.dll", false), nullptr);
}

namespace {

void put16(std::vector<u8>& out, u16 v) {
    out.push_back(static_cast<u8>(v));
    out.push_back(static_cast<u8>(v >> 8));
}
void put32(std::vector<u8>& out, u32 v) {
    put16(out, static_cast<u16>(v));
    put16(out, static_cast<u16>(v >> 16));
}

struct Member {
    std::string name;
    std::vector<u8> data;
    bool deflate;
};

/// A ZIP archive (APPNOTE 4.3): local headers + data, central directory,
/// end record. A deflate member is one stored DEFLATE block (RFC 1951 3.2.4).
std::vector<u8> zip_of(const std::vector<Member>& members) {
    std::vector<u8> out, directory;
    for (const Member& m : members) {
        std::vector<u8> payload;
        if (m.deflate) {
            payload.push_back(0x01);   // BFINAL=1, BTYPE=00
            put16(payload, static_cast<u16>(m.data.size()));
            put16(payload, static_cast<u16>(~m.data.size()));
        }
        payload.insert(payload.end(), m.data.begin(), m.data.end());
        const u32 crc = compression::zip::crc32(m.data);
        const u32 local_at = static_cast<u32>(out.size());
        put32(out, 0x04034b50);
        put16(out, 20);
        put16(out, 0);
        put16(out, m.deflate ? 8 : 0);
        put32(out, 0);   // time, date
        put32(out, crc);
        put32(out, static_cast<u32>(payload.size()));
        put32(out, static_cast<u32>(m.data.size()));
        put16(out, static_cast<u16>(m.name.size()));
        put16(out, 0);
        out.insert(out.end(), m.name.begin(), m.name.end());
        out.insert(out.end(), payload.begin(), payload.end());

        put32(directory, 0x02014b50);
        put16(directory, 20);
        put16(directory, 20);
        put16(directory, 0);
        put16(directory, m.deflate ? 8 : 0);
        put32(directory, 0);
        put32(directory, crc);
        put32(directory, static_cast<u32>(payload.size()));
        put32(directory, static_cast<u32>(m.data.size()));
        put16(directory, static_cast<u16>(m.name.size()));
        put16(directory, 0);
        put16(directory, 0);
        put16(directory, 0);
        put16(directory, 0);
        put32(directory, 0);
        put32(directory, local_at);
        directory.insert(directory.end(), m.name.begin(), m.name.end());
    }
    const u32 directory_at = static_cast<u32>(out.size());
    out.insert(out.end(), directory.begin(), directory.end());
    put32(out, 0x06054b50);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<u16>(members.size()));
    put16(out, static_cast<u16>(members.size()));
    put32(out, static_cast<u32>(directory.size()));
    put32(out, directory_at);
    put16(out, 0);
    return out;
}

}  // namespace

TEST(Zip, Crc32CheckValue) {
    const std::string nine = "123456789";
    EXPECT_EQ(compression::zip::crc32(
                  std::span(reinterpret_cast<const u8*>(nine.data()), nine.size())),
              0xCBF43926u);
}

TEST(Zip, ExtractsStoredAndDeflatedMembers) {
    const std::vector<u8> a = {'a', 'b', 'c'};
    const std::vector<u8> b = {'M', 'Z', 0, 1, 2, 3, 4, 5};
    const auto archive = zip_of({{"x/a.txt", a, false}, {"runtimes/b.dll", b, true}});
    auto ra = compression::zip::extract_member(archive, "x/a.txt");
    ASSERT_TRUE(ra.is_ok());
    EXPECT_EQ(ra.value(), a);
    auto rb = compression::zip::extract_member(archive, "runtimes/b.dll");
    ASSERT_TRUE(rb.is_ok());
    EXPECT_EQ(rb.value(), b);
    auto missing = compression::zip::extract_member(archive, "runtimes/B.dll");
    ASSERT_TRUE(missing.is_err());
    EXPECT_EQ(missing.error(), Error::NotFound);
}

TEST(Zip, DamageIsRefused) {
    const std::vector<u8> b = {'M', 'Z', 0, 1, 2, 3, 4, 5};
    auto archive = zip_of({{"b.dll", b, false}});
    // Corrupt one data byte: the CRC no longer matches.
    archive[30 + 5 + 2] ^= 0xFF;
    auto r = compression::zip::extract_member(archive, "b.dll");
    ASSERT_TRUE(r.is_err());
    EXPECT_EQ(r.error(), Error::InvalidFormat);
    const std::vector<u8> html = {'<', 'h', 't', 'm', 'l', '>'};
    EXPECT_TRUE(compression::zip::extract_member(html, "b.dll").is_err());
}

TEST(IcuModules, OnlyTheRecordedFileIsAcceptedFromThePackage) {
    const InboxComponent* c = find_inbox_component("icudt72.dll", false);
    ASSERT_NE(c, nullptr);
    std::string why;
    const std::vector<u8> forged = {'M', 'Z', 0x90, 0x00, 1, 2, 3, 4};
    EXPECT_FALSE(extract_inbox_component(*c, zip_of({{"other.dll", forged, true}}), why));
    EXPECT_NE(why.find("has no member"), std::string::npos);
    why.clear();
    EXPECT_FALSE(extract_inbox_component(*c, zip_of({{std::string(c->member), forged, true}}),
                                         why));
    EXPECT_EQ(why, "the file's SHA-256 is not the recorded one");
    why.clear();
    const std::vector<u8> html = {'<', 'h', 't', 'm', 'l', '>'};
    EXPECT_FALSE(extract_inbox_component(*c, html, why));
    EXPECT_EQ(why, "the package is not a readable ZIP archive");
}
