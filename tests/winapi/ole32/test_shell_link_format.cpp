// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_shell_link_format.cpp
/// @brief The [MS-SHLLINK] reader / writer behind CLSID_ShellLink's
///        IPersistFile and IPersistStream. Expected values:
///        tests/oracle_data/shelllink_load_probe{32,64}.expected (x86 = x64
///        for every line used here; the quoted line is the source).

#include <gtest/gtest.h>

#include <winapi/com/ole32/shell_link_format.hpp>

#include <cstring>
#include <string>
#include <vector>

namespace sl = vitreo::winapi::shell_link;
using vitreo::u8;
using vitreo::u16;
using vitreo::u32;
using vitreo::usize;

namespace {

std::vector<u8> from_hex(const std::string& hex) {
    std::vector<u8> out;
    for (usize i = 0; i + 1 < hex.size(); i += 2) out.push_back(static_cast<u8>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    return out;
}

// "missing idlist hex=": the LinkTargetIDList Windows writes for
// SetPath("C:\vprobe_nowhere\Long Missing Name.exe") on a target that does
// not exist.
const std::string kMissingIdList =
    "14001f50e04fd020ea3a6910a2d808002b30309d19002f433a5c00000000000000000000000000000000000000"
    "6c003100000000000000000010007670726f62655f6e6f776865726500004e0009000400efbe00000000000000"
    "002e00000000000000000000000000000000000000000000000000000000007600700072006f00620065005f00"
    "6e006f007700680065007200650000001e0080003200000000000000000000004c6f6e67204d697373696e6720"
    "4e616d652e657865005c0009000400efbe00000000000000002e00000000000000000000000000000000000000"
    "000000000000000000004c006f006e00670020004d0069007300730069006e00670020004e0061006d0065002e"
    "00650078006500000024000000";
const std::string kMissingTarget = "C:\\vprobe_nowhere\\Long Missing Name.exe";

sl::Reader reader_for(const std::vector<u8>& bytes, usize& at) {
    return [&bytes, &at](u8* out, usize size) {
        const usize n = std::min(size, bytes.size() - at);
        if (n != 0) std::memcpy(out, bytes.data() + at, n);
        at += n;
        return n;
    };
}

std::vector<u8> header(u32 flags, u32 show = 1, u16 hotkey = 0, u32 icon = 0) {
    std::vector<u8> b(0x4C, 0);
    b[0] = 0x4C;
    const u8 clsid[16] = {0x01, 0x14, 0x02, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46};
    std::memcpy(b.data() + 4, clsid, 16);
    std::memcpy(b.data() + 0x14, &flags, 4);
    std::memcpy(b.data() + 0x38, &icon, 4);
    std::memcpy(b.data() + 0x3C, &show, 4);
    std::memcpy(b.data() + 0x40, &hotkey, 2);
    return b;
}
void wstr(std::vector<u8>& b, const std::u16string& s) {
    b.push_back(static_cast<u8>(s.size()));
    b.push_back(static_cast<u8>(s.size() >> 8));
    for (char16_t c : s) { b.push_back(static_cast<u8>(c)); b.push_back(static_cast<u8>(c >> 8)); }
}

u32 read(const std::vector<u8>& bytes, sl::LinkData& out, usize* consumed = nullptr) {
    usize at = 0;
    std::string unresolved;
    const u32 hr = sl::read_link(reader_for(bytes, at), out, unresolved);
    if (consumed) *consumed = at;
    return hr;
}

}  // namespace

TEST(ShellLinkFormat, IdListMatchesWhatWindowsWritesForAMissingTarget) {
    auto built = sl::build_idlist(kMissingTarget, sl::TargetFacts{});
    ASSERT_TRUE(built.has_value());
    EXPECT_EQ(*built, from_hex(kMissingIdList));
    // "missing_target getpath hr=0x00000000 "C:\vprobe_nowhere\Long Missing Name.exe"".
    EXPECT_EQ(sl::idlist_path(from_hex(kMissingIdList)), kMissingTarget);
    // A drive root is My Computer + the volume item only (measured dump).
    auto root = sl::build_idlist("C:\\", sl::TargetFacts{});
    ASSERT_TRUE(root.has_value());
    EXPECT_EQ(root->size(), 20u + 25u + 2u);
    EXPECT_EQ(sl::idlist_path(*root), "C:\\");
    EXPECT_FALSE(sl::build_idlist("\\\\server\\share\\x", sl::TargetFacts{}).has_value());
    EXPECT_FALSE(sl::idlist_path({0x04, 0x00, 0x99, 0x00, 0x00, 0x00}).has_value());
}

TEST(ShellLinkFormat, RelativePathMatchesWindows) {
    // "stringdata relpath count=43 "..\..\..\..\..\Windows\System32\notepad.exe""
    // for a link in %TEMP% (C:\Users\<user>\AppData\Local\Temp).
    EXPECT_EQ(sl::relative_path("C:\\Users\\localadmin\\AppData\\Local\\Temp\\vprobe_full.lnk",
                                "C:\\Windows\\System32\\notepad.exe"),
              "..\\..\\..\\..\\..\\Windows\\System32\\notepad.exe");
    EXPECT_EQ(sl::relative_path("C:\\a\\b.lnk", "D:\\x.exe"), "");
}

TEST(ShellLinkFormat, SavingAMissingTargetMatchesWindowsByteForByte) {
    // "save missing": flags=0x00000089 attrs=0x0 ... show=1, idlist size=283,
    // stringdata relpath count=51, terminal, "file bytes=469".
    sl::LinkData data;
    data.target = kMissingTarget;
    std::string unresolved;
    const std::vector<u8> bytes =
        sl::write_link(data, "C:\\Users\\localadmin\\AppData\\Local\\Temp\\vprobe_missing.lnk", unresolved);
    EXPECT_TRUE(unresolved.empty());
    ASSERT_EQ(bytes.size(), 469u);
    u32 flags = 0;
    std::memcpy(&flags, bytes.data() + 0x14, 4);
    EXPECT_EQ(flags, 0x89u);
    EXPECT_EQ(bytes[0x3C], 1u);
    EXPECT_EQ(bytes[0x4C] | (bytes[0x4D] << 8), 283);
    EXPECT_EQ(std::vector<u8>(bytes.begin() + 0x4E, bytes.begin() + 0x4E + 283), from_hex(kMissingIdList));
    sl::LinkData back;
    usize consumed = 0;
    EXPECT_EQ(read(bytes, back, &consumed), 0u);
    EXPECT_EQ(consumed, bytes.size());
    EXPECT_EQ(back.target, kMissingTarget);
    EXPECT_EQ(back.relative_path, "..\\..\\..\\..\\..\\vprobe_nowhere\\Long Missing Name.exe");
}

TEST(ShellLinkFormat, LoadResultsMatchWindows) {
    sl::LinkData d;
    // "stream load empty hr=0x00000000", "load emptyfile hr=0x00000000".
    EXPECT_EQ(read({}, d), 0u);
    // "load short hr=0x80004005", "load badsize", "load badclsid", "load garbage".
    std::vector<u8> h = header(0x80);
    EXPECT_EQ(read(std::vector<u8>(h.begin(), h.begin() + 0x20), d), 0x80004005u);
    std::vector<u8> bad = h; bad[0] = 0x50;
    EXPECT_EQ(read(bad, d), 0x80004005u);
    bad = h; bad[4] ^= 1;
    EXPECT_EQ(read(bad, d), 0x80004005u);
    EXPECT_EQ(read(std::vector<u8>(0x60, 0x41), d), 0x80004005u);
    // "stream load header_exact hr=0x80070490": IDList promised, none there.
    EXPECT_EQ(read(header(0x81), d), 0x80070490u);
    // "load truncstring hr=0x00000000 description_after=... "?????????"": 9 of 200 chars.
    std::vector<u8> t = header(0x84);
    t.push_back(200); t.push_back(0);
    t.insert(t.end(), 18, 0x41);
    EXPECT_EQ(read(t, d), 0u);
    EXPECT_EQ(d.description.size(), 9u * 3u);  // nine U+4141, three UTF-8 bytes each
    // "load noterminal ... "NoTerm"".
    std::vector<u8> n = header(0x84);
    wstr(n, u"NoTerm");
    EXPECT_EQ(read(n, d), 0u);
    EXPECT_EQ(d.description, "NoTerm");
}

TEST(ShellLinkFormat, LinksWithoutAnIdListHaveNoTarget) {
    // The shape earlier Vitreo builds wrote: target only in RelativePath.
    // "minimal getpath ... hr=0x00000001 """ and its other getters.
    std::vector<u8> b = header(0x80 | 0x08 | 0x04 | 0x10 | 0x20 | 0x40, 3, 0x0242, 2);
    wstr(b, u"Minimal description");
    wstr(b, u"C:\\Windows\\System32\\cmd.exe");
    wstr(b, u"C:\\Users");
    wstr(b, u"/k echo");
    wstr(b, u"C:\\Windows\\System32\\imageres.dll");
    b.insert(b.end(), 4, 0);
    sl::LinkData d;
    usize consumed = 0;
    ASSERT_EQ(read(b, d, &consumed), 0u);
    EXPECT_EQ(consumed, b.size());
    EXPECT_EQ(d.target, "");
    EXPECT_EQ(d.description, "Minimal description");
    EXPECT_EQ(d.working_dir, "C:\\Users");
    EXPECT_EQ(d.arguments, "/k echo");
    EXPECT_EQ(d.icon_location, "C:\\Windows\\System32\\imageres.dll");
    EXPECT_EQ(d.icon_index, 2);
    EXPECT_EQ(d.show_cmd, 3u);
    EXPECT_EQ(d.hotkey, 0x0242);
    // "load ansi": ANSI StringData when IsUnicode is clear.
    std::vector<u8> a = header(0x08 | 0x04 | 0x20);
    for (const std::string s : {"Ansi description", "C:\\Windows\\System32\\cmd.exe", "/c ver"}) {
        a.push_back(static_cast<u8>(s.size())); a.push_back(0);
        a.insert(a.end(), s.begin(), s.end());
    }
    a.insert(a.end(), 4, 0);
    ASSERT_EQ(read(a, d), 0u);
    EXPECT_EQ(d.target, "");
    EXPECT_EQ(d.description, "Ansi description");
    EXPECT_EQ(d.arguments, "/c ver");
}
