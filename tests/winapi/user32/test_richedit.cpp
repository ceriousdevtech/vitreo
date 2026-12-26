// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_richedit.cpp
/// @brief The Rich Edit model and class procedure against the Windows 11
///        measurement tests/oracle_data/richedit_model_probe{32,64}.expected
///        (tools/oracle_probe/richedit_model_probe.c). x86 and x64 agree in
///        every value checked here.

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/user32/messages/richedit_model.hpp>
#include <winapi/user32/messages/sdk_richedit.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>

#include <string>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;
namespace re = vitreo::winapi::sdk_richedit;
namespace rich = vitreo::winapi::richedit;

namespace {

// The probe's RTF document.
const char* kProbeRtf =
    "{\\rtf1\\ansi\\ansicpg1252\\deff0{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}{\\f1\\fmodern Courier New;}}"
    "{\\colortbl ;\\red255\\green0\\blue0;}\\viewkind4\\uc1\\pard\\f0\\fs20 Hello \\b bold\\b0  \\cf1 red\\cf0  caf\\'e9 \\u8364?\\par"
    "\\pard\\qc centered \\i it\\i0\\par\\pard\\li720\\f1\\fs24 mono http://example.com/x end\\par"
    "{\\field{\\*\\fldinst{HYPERLINK \"http://friendly.example/\"}}{\\fldrslt{Friendly}}}\\f0\\fs20  tail\\tab x\\line y\\par}";

// "rtf ... gettextex default" (GT_DEFAULT): CR paragraph marks, VT for \line.
const std::u16string kProbeText =
    u"Hello bold red café €\rcentered it\rmono http://example.com/x end\r"
    u"HYPERLINK \"http://friendly.example/\"Friendly tail\tx\u000by";

rich::Document probe_document() {
    rich::Fragment f;
    const auto r = rich::read_rtf(kProbeRtf, rich::default_char_format(), rich::default_para_format(), true, 1252, f);
    EXPECT_TRUE(r.ok);
    rich::Document d;
    (void)d.replace(0, d.length(), f, true);
    return d;
}

} // namespace

TEST(RichEditModel, RtfStreamTextMatchesWindows) {
    const auto d = probe_document();
    // "streamin flags=2 ret=117": 117 characters; the last \par merged with
    // the final mark.
    EXPECT_EQ(d.length(), 117);
    EXPECT_EQ(d.text().substr(0, static_cast<usize>(d.length())), kProbeText);
    // WM_GETTEXT uses CRLF for CR and VT ("rtf len=121").
    EXPECT_EQ(rich::text_of(d, 0, d.length(), true, false).size(), 121u);
    // SF_TEXT stream out drops hidden text ("streamout flags=1 ... len=85").
    const std::u16string plain = rich::text_of(d, 0, d.length(), true, true);
    EXPECT_EQ(plain.size(), 85u);
    EXPECT_EQ(plain.substr(0, 6), u"Hello ");
}

TEST(RichEditModel, RtfCharacterAndParagraphFormatsMatchWindows) {
    const auto d = probe_document();
    // "at 0": Arial 10 pt, fswiss pitch 0x20, charset 0.
    const auto& c0 = d.char_format(0);
    EXPECT_EQ(c0.face, u"Arial");
    EXPECT_EQ(c0.height, 200);
    EXPECT_EQ(c0.effects, 0x44000000u);
    EXPECT_EQ(c0.pitch, 0x20);
    EXPECT_EQ(c0.charset, 0);
    EXPECT_EQ(c0.weight, 400);
    // "at 6": bold, weight 700.
    EXPECT_EQ(d.char_format(6).effects, 0x44000001u);
    EXPECT_EQ(d.char_format(6).weight, 700);
    // "at 12": red (color 0x0000ff), CFE_AUTOCOLOR clear.
    EXPECT_EQ(d.char_format(12).effects, 0x04000000u);
    EXPECT_EQ(d.char_format(12).color, 0x000000FFu);
    // "at 40": Courier New 12 pt, fmodern without \fcharset = charset 1.
    EXPECT_EQ(d.char_format(40).face, u"Courier New");
    EXPECT_EQ(d.char_format(40).height, 240);
    EXPECT_EQ(d.char_format(40).pitch, 0x30);
    EXPECT_EQ(d.char_format(40).charset, 1);
    // "at 80" (inside the HYPERLINK instruction): CFE_LINK | CFE_LINKPROTECTED,
    // CFM_HIDDEN reported indeterminate (mask fffffeff); Vitreo stores the
    // instruction as hidden text.
    EXPECT_EQ(d.char_format(80).effects & 0x00FFFEFFu, 0x00800020u);
    EXPECT_EQ(d.char_format(100).effects & 0x00FFFFFFu, 0x00800020u);   // "Friendly"
    // Paragraphs: "at 22" centred, "at 40" \li720.
    EXPECT_EQ(d.para_format(0).alignment, re::PFA_LEFT);
    EXPECT_EQ(d.para_format(22).alignment, re::PFA_CENTER);
    EXPECT_EQ(d.para_format(40).start_indent, 720);
    EXPECT_EQ(d.para_format(40).offset, 0);
}

TEST(RichEditModel, NonRtfFailsWithMinusSixteen) {
    rich::Fragment f;
    const auto r = rich::read_rtf("not rtf at all", rich::default_char_format(), rich::default_para_format(), true,
                                  1252, f);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(static_cast<u32>(r.error), 4294967280u);   // "error=4294967280"
}

TEST(RichEditModel, AutoUrlDetectionMarksTheMeasuredRange) {
    auto d = probe_document();
    rich::UrlDetect u;
    u.flags = re::AURL_ENABLEURL;
    EXPECT_TRUE(rich::detect_links(d, u));
    // "url at 40..56" have CFE_LINK, "url at 60" not; EN_LINK chrg=39,59.
    for (i32 cp : {40, 44, 48, 52, 56}) EXPECT_EQ(d.char_format(cp).effects, 0x44000020u) << cp;
    EXPECT_EQ(d.char_format(60).effects, 0x44000000u);
    const auto range = rich::link_range(d, 50);
    ASSERT_TRUE(range.has_value());
    EXPECT_EQ(range->first, 39);
    EXPECT_EQ(range->second, 59);
}

TEST(RichEditModel, PlainTextFoldsLineEnds) {
    const auto f = rich::plain_fragment(u"a\r\nb\nc\rd", rich::default_char_format(), rich::default_para_format());
    EXPECT_EQ(f.text, u"a\rb\rc\rd");   // "gettextex default len=7"
    EXPECT_EQ(f.paras.size(), 3u);
}

TEST(RichEditModel, FindAndWordBreakMatchWindows) {
    rich::Document d;
    std::u16string t;
    for (int i = 0; i < 40; ++i) t += u"line " + std::u16string(1, static_cast<char16_t>(u'0' + i % 10)) + u"\r";
    // The probe's lines are "line 0".."line 39"; build them exactly.
    t.clear();
    for (int i = 0; i < 40; ++i) {
        t += u"line ";
        for (char c : std::to_string(i)) t.push_back(static_cast<char16_t>(c));
        t += u"\r";
    }
    t.pop_back();
    (void)d.replace(0, 0, rich::plain_fragment(t, rich::default_char_format(), rich::default_para_format()), true);
    // "find down ret=14", "find up ret=190", "find whole ret=14", "find case ret=-1".
    auto hit = rich::find_text(d, 0, -1, u"line 2", true, false, false);
    ASSERT_TRUE(hit);
    EXPECT_EQ(hit->first, 14);
    hit = rich::find_text(d, 200, 0, u"line 2", false, false, false);
    ASSERT_TRUE(hit);
    EXPECT_EQ(hit->first, 190);
    hit = rich::find_text(d, 0, -1, u"line 2", true, false, true);
    ASSERT_TRUE(hit);
    EXPECT_EQ(hit->first, 14);
    EXPECT_FALSE(rich::find_text(d, 0, -1, u"LINE 3", true, true, false));
    // "wordbreak right ret=5 left=6 class=00000032 isdelim=1".
    EXPECT_EQ(rich::word_break(d, re::WB_MOVEWORDRIGHT, 2), 5);
    EXPECT_EQ(rich::word_break(d, re::WB_MOVEWORDLEFT, 7), 6);
    EXPECT_EQ(rich::word_break(d, re::WB_CLASSIFY, 4), 0x32);
    EXPECT_EQ(rich::word_break(d, re::WB_ISDELIMITER, 4), 1);
}

TEST(RichEditModel, RtfStreamOutHasTheWindowsLayout) {
    const auto d = probe_document();
    rich::RtfWriteOptions o;
    o.code_page = 1252;
    o.os_build = 26100;
    const std::string out = rich::write_rtf(d, 0, d.length() + 1, o);
    // "streamout flags=2": the header lines and the NUL terminator.
    EXPECT_EQ(out.rfind("{\\rtf1\\ansi\\ansicpg1252\\deff0\\nouicompat{\\fonttbl{\\f0\\fswiss\\fcharset0 Arial;}"
                        "{\\f1\\fmodern Courier New;}}\r\n",
                        0),
              0u);
    EXPECT_NE(out.find("{\\*\\generator Riched20 10.0.26100}\\viewkind4\\uc1 \r\n"), std::string::npos);
    EXPECT_NE(out.find("\\pard\\qc centered \\i it\\i0\\par\r\n"), std::string::npos) << out;
    EXPECT_NE(out.find("caf\\'e9 \\'80\\par\r\n"), std::string::npos);
    EXPECT_NE(out.find("{{\\field{\\*\\fldinst{HYPERLINK \"http://friendly.example/\"}}{\\fldrslt{\\ul\\cf2 Friendly}}}}"),
              std::string::npos);
    ASSERT_GE(out.size(), 4u);
    EXPECT_EQ(out.substr(out.size() - 4), std::string("}\r\n\0", 4));
    // The output reads back as the same text.
    rich::Fragment f;
    ASSERT_TRUE(rich::read_rtf(out.substr(0, out.size() - 1), rich::default_char_format(), rich::default_para_format(),
                               true, 1252, f).ok);
    EXPECT_EQ(f.text, kProbeText);
}

// ---------------------------------------------------------------------------
// The class procedure
// ---------------------------------------------------------------------------

class RichEditControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr kBuf = 0x5000;
    HwndManager hwnd_mgr;
    MessageQueue queue;
    CocoaBridge bridge;
    GuestMemory memory;
    cpu::CpuState state;
    std::unique_ptr<MessageSendManager> msm;
    std::unique_ptr<Marshaler> m;
    HWND parent = 0, rich_hwnd = 0;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(kBuf, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (GetParam()) state.init_long_mode(); else state.init_protected_mode();
        m = std::make_unique<Marshaler>(memory);
        m->attach_cpu(state);
        msm = std::make_unique<MessageSendManager>(hwnd_mgr, queue, bridge);
        msm->set_wndproc_callback([](HWND, u32, u64, u64, u64) -> u64 { return 0; });
        WindowData p{};
        p.class_name = L"ReProbeParent";
        p.wndproc = 0x401000;
        parent = hwnd_mgr.create(p);
        WindowData d{};
        d.class_name = L"RICHEDIT50W";
        d.parent = parent;
        d.ctrl_id = 77;
        // The probe's style: WS_CHILD | WS_CLIPSIBLINGS | WS_VSCROLL | WS_TABSTOP
        // | ES_READONLY | ES_AUTOVSCROLL | ES_MULTILINE, 300 x 120.
        d.style = 0x44210844u;
        d.client_rect = {0, 0, 300, 120};
        rich_hwnd = hwnd_mgr.create(d);
    }
    u64 send(u32 msg, u64 wp = 0, u64 lp = 0) {
        state.gpr.rax = 0xDEADBEEF;
        EXPECT_TRUE(msm->dispatch_marshaled_control(*m, rich_hwnd, msg, wp, lp, false, true)) << std::hex << msg;
        return GetParam() ? state.gpr.rax : (state.gpr.rax & 0xFFFFFFFFull);
    }
    u64 all_ones() const { return GetParam() ? ~0ull : 0xFFFFFFFFull; }
    void put_wide(GuestAddr at, std::u16string_view s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
    }
};

TEST_P(RichEditControlTest, DefaultsMatchWindows) {
    // "-- defaults".
    EXPECT_EQ(send(re::EM_GETEVENTMASK), 0u);
    EXPECT_EQ(send(re::EM_GETOPTIONS), 0x840u);
    EXPECT_EQ(send(re::EM_GETTEXTMODE), 0x2Au);
    EXPECT_EQ(send(re::EM_GETLIMITTEXT), 32767u);
    EXPECT_EQ(send(re::EM_GETAUTOURLDETECT), 0u);
    EXPECT_EQ(send(re::EM_GETEDITSTYLE), 0u);
    EXPECT_EQ(send(re::EM_GETLANGOPTIONS), 0x182u);
    EXPECT_EQ(send(0x0087 /*WM_GETDLGCODE*/), 0x8Fu);
    EXPECT_EQ(send(re::EM_CANUNDO), 0u);
    EXPECT_EQ(send(re::EM_CANREDO), 0u);
    EXPECT_EQ(send(re::EM_GETMODIFY), 0u);
    EXPECT_EQ(send(re::EM_SELECTIONTYPE), 0u);
    EXPECT_EQ(send(re::EM_GETMARGINS), 0x00010001u);
    EXPECT_EQ(send(0x0031 /*WM_GETFONT*/), 0u);
    (void)memory.write_u32(kBuf, 0xFFFF);
    (void)memory.write_u32(kBuf + 4, 0xFFFF);
    EXPECT_EQ(send(re::EM_GETZOOM, kBuf, kBuf + 4), 1u);
    EXPECT_EQ(memory.read_u32(kBuf).value(), 0u);
    EXPECT_EQ(memory.read_u32(kBuf + 4).value(), 0u);
    // "rect=1,0,299,120".
    EXPECT_EQ(send(re::EM_GETRECT, 0, kBuf), 0u);
    EXPECT_EQ(memory.read_u32(kBuf).value(), 1u);
    EXPECT_EQ(memory.read_u32(kBuf + 4).value(), 0u);
    EXPECT_EQ(memory.read_u32(kBuf + 8).value(), 299u);
    EXPECT_EQ(memory.read_u32(kBuf + 12).value(), 120u);
}

TEST_P(RichEditControlTest, DefaultCharAndParaFormatsMatchWindows) {
    const bool x64 = GetParam();
    const auto L = re::CHARFORMAT2W::at(x64);
    ASSERT_EQ(L.size, 116u);
    ASSERT_EQ(L.wWeight, 92u);   // the C++ layout the DLL fills ("cfraw")
    (void)memory.write_u32(kBuf, L.size);
    EXPECT_EQ(send(re::EM_GETCHARFORMAT, re::SCF_DEFAULT, kBuf), 0xFFFFFFFFu);
    EXPECT_EQ(memory.read_u32(kBuf + L.dwMask).value(), 0xFFFFFFFFu);
    EXPECT_EQ(memory.read_u32(kBuf + L.dwEffects).value(), 0x44000000u);
    EXPECT_EQ(memory.read_u32(kBuf + L.yHeight).value(), 195u);
    EXPECT_EQ(memory.read_u16(kBuf + L.szFaceName).value(), u'S');
    EXPECT_EQ(memory.read_u16(kBuf + L.wWeight).value(), 400u);
    EXPECT_EQ(memory.read_u32(kBuf + L.lcid).value(), 0x409u);
    EXPECT_EQ(memory.read_u8(kBuf + L.bUnderlineType).value(), 1u);
    // "cf1 ret=f800003f": CHARFORMATW; "cfbad ret=00000000": cbSize 7.
    (void)memory.write_u32(kBuf, re::CHARFORMATW::at(x64).size);
    EXPECT_EQ(send(re::EM_GETCHARFORMAT, re::SCF_DEFAULT, kBuf), 0xF800003Fu);
    (void)memory.write_u32(kBuf, 7);
    EXPECT_EQ(send(re::EM_GETCHARFORMAT, re::SCF_DEFAULT, kBuf), 0u);
    // "default pf ret=d0fffdff ... align=1 ... style=-1 outline=1".
    const auto P = re::PARAFORMAT2::at(x64);
    (void)memory.write_u32(kBuf, P.size);
    EXPECT_EQ(send(re::EM_GETPARAFORMAT, 0, kBuf), 0xD0FFFDFFu);
    EXPECT_EQ(memory.read_u16(kBuf + P.wAlignment).value(), 1u);
    EXPECT_EQ(static_cast<i16>(memory.read_u16(kBuf + P.sStyle).value()), -1);
    EXPECT_EQ(memory.read_u8(kBuf + P.bOutlineLevel).value(), 1u);
}

TEST_P(RichEditControlTest, SetTextStorageAndLengthsMatchWindows) {
    put_wide(kBuf, u"a\r\nb\nc\rd");
    EXPECT_EQ(send(0x000C /*WM_SETTEXT*/, 0, kBuf), 1u);
    // "settext lengths default=7 crlf=20 bytes_acp=7 chars_crlf=10 wm=10".
    const auto G = re::GETTEXTLENGTHEX::at(GetParam());
    const GuestAddr g = kBuf + 0x800;
    auto len = [&](u32 flags, u32 cp) {
        (void)memory.write_u32(g + G.flags, flags);
        (void)memory.write_u32(g + G.codepage, cp);
        return send(re::EM_GETTEXTLENGTHEX, g, 0);
    };
    EXPECT_EQ(len(re::GTL_DEFAULT, 1200), 7u);
    EXPECT_EQ(len(re::GTL_USECRLF, 1200), 20u);
    EXPECT_EQ(len(re::GTL_NUMBYTES | re::GTL_PRECISE, 0), 7u);
    EXPECT_EQ(len(re::GTL_NUMCHARS | re::GTL_USECRLF | re::GTL_PRECISE, 1200), 10u);
    EXPECT_EQ(send(0x000E /*WM_GETTEXTLENGTH*/), 10u);
    // "lines=4", line indexes 0 2 4 6, lengths 1, EM_GETLINE "a\r" (2).
    EXPECT_EQ(send(re::EM_GETLINECOUNT), 4u);
    for (u64 i = 0; i < 4; ++i) {
        EXPECT_EQ(send(re::EM_LINEINDEX, i), i * 2);
        EXPECT_EQ(send(re::EM_LINELENGTH, i * 2), 1u);
    }
    (void)memory.write_u16(kBuf + 0x100, 255);
    EXPECT_EQ(send(re::EM_GETLINE, 0, kBuf + 0x100), 2u);
    EXPECT_EQ(memory.read_u16(kBuf + 0x102).value(), u'\r');
    // WM_GETTEXT gives CRLF ("settext len=10").
    EXPECT_EQ(send(0x000D /*WM_GETTEXT*/, 64, kBuf + 0x200), 10u);
    EXPECT_EQ(memory.read_u16(kBuf + 0x202).value(), u'\r');
    EXPECT_EQ(memory.read_u16(kBuf + 0x204).value(), u'\n');
}

TEST_P(RichEditControlTest, OptionsLimitsZoomAndModesMatchWindows) {
    // "-- misc" (one message per statement).
    EXPECT_EQ(send(re::EM_SETBKGNDCOLOR, 0, 0x030201), 0x00FFFFFFu);
    EXPECT_EQ(send(re::EM_SETBKGNDCOLOR, 1, 0), 0x00030201u);
    EXPECT_EQ(send(re::EM_SETBKGNDCOLOR, 1, 0), 0x00FFFFFFu);
    EXPECT_EQ(send(re::EM_SETREADONLY, 0), 1u);
    EXPECT_EQ(hwnd_mgr.find(rich_hwnd)->style & 0x800u, 0u);
    EXPECT_EQ(send(re::EM_GETOPTIONS), 0x40u);
    EXPECT_EQ(send(re::EM_SETOPTIONS, re::ECOOP_OR, re::ECO_READONLY), 0x840u);
    EXPECT_NE(hwnd_mgr.find(rich_hwnd)->style & 0x800u, 0u);
    EXPECT_EQ(send(re::EM_SETOPTIONS, re::ECOOP_XOR, re::ECO_SELECTIONBAR), 0x01000840u);
    EXPECT_EQ(send(re::EM_SETOPTIONS, re::ECOOP_SET, re::ECO_AUTOVSCROLL | re::ECO_READONLY), 0x840u);
    EXPECT_EQ(send(re::EM_SETOPTIONS, 9, 0), 0x840u);
    EXPECT_EQ(send(re::EM_EXLIMITTEXT, 0, 10), 0u);
    EXPECT_EQ(send(re::EM_GETLIMITTEXT), 10u);
    EXPECT_EQ(send(re::EM_LIMITTEXT, 0), 0u);
    EXPECT_EQ(send(re::EM_GETLIMITTEXT), 0x10000u);
    EXPECT_EQ(send(re::EM_EXLIMITTEXT, 0, 0), 0u);
    EXPECT_EQ(send(re::EM_GETLIMITTEXT), 0x10000u);
    put_wide(kBuf, u"x");
    EXPECT_EQ(send(0x000C, 0, kBuf), 1u);
    EXPECT_EQ(send(re::EM_SETTEXTMODE, re::TM_PLAINTEXT), 0x8000FFFFu);
    EXPECT_EQ(send(re::EM_SETZOOM, 3, 2), 1u);
    EXPECT_EQ(send(re::EM_SETZOOM, 65, 1), 0u);
    EXPECT_EQ(send(re::EM_SETZOOM, 0, 0), 1u);
    EXPECT_EQ(send(re::EM_SETEDITSTYLE, re::SES_EMULATESYSEDIT, re::SES_EMULATESYSEDIT), 0u);
    EXPECT_EQ(send(re::EM_SETUNDOLIMIT, 5), 5u);
    EXPECT_EQ(send(re::EM_HIDESELECTION, 1), 0u);
    EXPECT_EQ(send(re::EM_SETEVENTMASK, 0, 0x04080007), 0u);
    EXPECT_EQ(send(re::EM_SETEVENTMASK, 0, re::ENM_LINK), 0x04080007u);
    EXPECT_EQ(send(re::EM_SETFONTSIZE, 2), 1u);
    EXPECT_EQ(send(re::EM_SETMODIFY, 1), 0u);
    EXPECT_EQ(send(re::EM_GETMODIFY), all_ones());
    EXPECT_EQ(send(re::EM_AUTOURLDETECT, 0x100), 0x80070057u);
    EXPECT_EQ(send(re::EM_AUTOURLDETECT, re::AURL_ENABLEURL), 0u);
    EXPECT_EQ(send(re::EM_GETAUTOURLDETECT), 1u);
}

TEST_P(RichEditControlTest, SelectionMessagesMatchWindows) {
    put_wide(kBuf, u"0123456789");
    EXPECT_EQ(send(0x000C, 0, kBuf), 1u);
    EXPECT_EQ(send(re::EM_SETSEL, 0, static_cast<u64>(-1)), 0u);
    EXPECT_EQ(send(re::EM_SELECTIONTYPE), 5u);
    EXPECT_EQ(send(re::EM_GETSEL), 0x000A0000u);
    // "exsetsel_ret=00000003", "getsel_after_reverse=00030001".
    (void)memory.write_u32(kBuf + 0x100, 3);
    (void)memory.write_u32(kBuf + 0x104, 1);
    EXPECT_EQ(send(re::EM_EXSETSEL, 0, kBuf + 0x100), 3u);
    EXPECT_EQ(send(re::EM_GETSEL), 0x00030001u);
    // EM_GETSELTEXT copies with a NUL.
    EXPECT_EQ(send(re::EM_GETSELTEXT, 0, kBuf + 0x200), 2u);
    EXPECT_EQ(memory.read_u16(kBuf + 0x200).value(), u'1');
    EXPECT_EQ(memory.read_u16(kBuf + 0x204).value(), 0u);
}

TEST_P(RichEditControlTest, StreamInRtfReturnsCharactersAndStreamOutBytes) {
    const char* rtf = kProbeRtf;
    const usize n = std::strlen(rtf);
    const GuestAddr es = kBuf + 0x3000;
    const auto L = re::EDITSTREAM::at(GetParam());
    (void)memory.write_u32(es + L.dwCookie, 0);
    (void)memory.write_u32(es + L.dwError, 0xabcdef01);
    if (GetParam()) (void)memory.write_u64(es + L.pfnCallback, 0x77770000);
    else (void)memory.write_u32(es + L.pfnCallback, 0x77770000);
    usize pos = 0;
    std::string out;
    msm->set_guest_call([&](GuestAddr, const u64* args, usize count, bool) -> u64 {
        EXPECT_EQ(count, 4u);
        const u32 cb = static_cast<u32>(args[2]);
        if (out.empty() && pos <= n && args[0] == 0) {
            const u32 take = static_cast<u32>(std::min<usize>(cb, n - pos));
            (void)memory.write_bytes(args[1], reinterpret_cast<const u8*>(rtf + pos), take);
            pos += take;
            (void)memory.write_u32(args[3], take);
            return 0;
        }
        std::string chunk(cb, '\0');
        (void)memory.read_bytes(args[1], reinterpret_cast<u8*>(chunk.data()), cb);
        out += chunk;
        (void)memory.write_u32(args[3], cb);
        return 0;
    });
    // "streamin flags=2 ret=117 error=0".
    EXPECT_EQ(send(re::EM_STREAMIN, re::SF_RTF, es), 117u);
    EXPECT_EQ(memory.read_u32(es + L.dwError).value(), 0u);
    EXPECT_EQ(send(0x000E), 121u);
    // SF_TEXT out: 85 bytes ("streamout flags=1 ret=85").
    (void)memory.write_u32(es + L.dwCookie, 1);
    out.assign("x");
    out.clear();
    out.push_back('\x01');
    const u64 bytes = send(re::EM_STREAMOUT, re::SF_TEXT, es);
    EXPECT_EQ(bytes, 85u);
    EXPECT_EQ(out.substr(1, 6), "Hello ");
    EXPECT_EQ(static_cast<u8>(out[1 + 18]), 0xE9u);   // é in code page 1252
}

// The Riched20.dll / Riched32.dll classes (richedit_classes_probe{32,64}.expected).
TEST_P(RichEditControlTest, Riched20And10ClassesMatchWindows) {
    for (const wchar_t* cls : {L"RichEdit20A", L"RichEdit20W", L"RICHEDIT"}) {
        const bool v1 = std::wstring(cls) == L"RICHEDIT";
        const bool ansi = std::wstring(cls) != L"RichEdit20W";
        WindowData d{};
        d.class_name = cls;
        d.parent = parent;
        d.ctrl_id = 5;
        d.style = 0x40000004u;   // WS_CHILD | ES_MULTILINE
        d.client_rect = {0, 0, 300, 120};
        rich_hwnd = hwnd_mgr.create(d);
        SCOPED_TRACE(::testing::Message() << (ansi ? "A" : "W") << " v1=" << v1);
        EXPECT_EQ(send(re::EM_GETOPTIONS), 0x40u);
        EXPECT_EQ(send(re::EM_GETTEXTMODE), v1 ? 0x26u : 0x2Au);
        EXPECT_EQ(send(re::EM_GETLANGOPTIONS), v1 ? 0x02u : 0x82u);
        EXPECT_EQ(send(re::EM_GETMARGINS), 0u);
        EXPECT_EQ(send(re::EM_GETLIMITTEXT), 0x7FFFu);
        EXPECT_EQ(send(0x0087), 0x8Fu);
        if (v1) EXPECT_NE(hwnd_mgr.find(rich_hwnd)->style & 0x40u, 0u);   // style=40000044
        const auto L = re::CHARFORMAT2A::at(GetParam());
        (void)memory.write_u32(kBuf, L.size);
        EXPECT_EQ(send(re::EM_GETCHARFORMAT, re::SCF_DEFAULT, kBuf), 0xFEFFFFFFu);
        EXPECT_EQ(memory.read_u32(kBuf + L.dwEffects).value(), 0x44000001u);
        EXPECT_EQ(memory.read_u32(kBuf + L.yHeight).value(), 195u);
        EXPECT_EQ(memory.read_u8(kBuf + L.bPitchAndFamily).value(), 0x22u);
        EXPECT_EQ(memory.read_u8(kBuf + L.szFaceName).value(), 'S');
        // WM_SETTEXT "a\r\nb\nc\rd" (sent as ANSI).
        const char text[] = "a\r\nb\nc\rd";
        (void)memory.write_bytes(kBuf + 0x400, reinterpret_cast<const u8*>(text), sizeof text);
        state.gpr.rax = 0;
        ASSERT_TRUE(msm->dispatch_marshaled_control(*m, rich_hwnd, 0x000C, 0, kBuf + 0x400, true, true));
        EXPECT_EQ(send(0x000E), v1 ? 8u : 10u);
        EXPECT_EQ(send(re::EM_GETLINECOUNT), 4u);
        EXPECT_EQ(send(re::EM_LINEINDEX, 1), v1 ? 3u : 2u);
        EXPECT_EQ(send(re::EM_LINELENGTH, 0), 1u);
        (void)memory.write_u16(kBuf + 0x600, 200);
        EXPECT_EQ(send(re::EM_GETLINE, 0, kBuf + 0x600), v1 ? 3u : 2u);   // "a\r\n" / "a\r"
        if (v1) EXPECT_EQ(memory.read_u8(kBuf + 0x602).value(), '\n');
        hwnd_mgr.destroy(rich_hwnd);
    }
}

// Where streams leave the selection and when selection messages scroll
// (richedit_select_scroll_probe{32,64}.expected; RichEdit20W, RICHEDIT50W,
// read-only or not): a stream leaves 0,0 at the top; EM_SETSEL scrolls the
// caret into view only while the control has the focus; taking the focus
// scrolls to the caret; SFF_SELECTION leaves the caret after the insertion.
TEST_P(RichEditControlTest, StreamSelectionAndCaretScrollMatchWindows) {
    std::string text;
    for (int i = 0; i < 200; ++i) text += "line " + std::to_string(i) + " of the licence text\r\n";
    const GuestAddr es = kBuf + 0x3000;
    const auto L = re::EDITSTREAM::at(GetParam());
    usize pos = 0;
    msm->set_guest_call([&](GuestAddr, const u64* args, usize, bool) -> u64 {
        const u32 cb = static_cast<u32>(args[2]);
        const u32 take = static_cast<u32>(std::min<usize>(cb, text.size() - pos));
        (void)memory.write_bytes(args[1], reinterpret_cast<const u8*>(text.data() + pos), take);
        pos += take;
        (void)memory.write_u32(args[3], take);
        return 0;
    });
    auto stream = [&](u32 flags) {
        pos = 0;
        if (GetParam()) (void)memory.write_u64(es + L.pfnCallback, 0x77770000);
        else (void)memory.write_u32(es + L.pfnCallback, 0x77770000);
        (void)send(re::EM_STREAMIN, flags, es);
    };
    auto sel = [&]() { return send(re::EM_GETSEL); };
    auto first = [&]() { return send(re::EM_GETFIRSTVISIBLELINE); };
    auto reset = [&]() {
        (void)send(re::EM_SETSEL, 0, 0);
        (void)memory.write_u32(kBuf + 0x100, 0);
        (void)memory.write_u32(kBuf + 0x104, 0);
        (void)send(re::EM_SETSCROLLPOS, 0, kBuf + 0x100);
    };
    stream(re::SF_TEXT);                                   // "text_unfocused"
    EXPECT_EQ(sel(), 0u);
    EXPECT_EQ(first(), 0u);
    (void)send(re::EM_SETSEL, 0, static_cast<u64>(-1));    // "setsel_all_unfocused": no scroll
    EXPECT_EQ(first(), 0u);
    reset();
    (void)send(0x0007 /*WM_SETFOCUS*/);
    stream(re::SF_TEXT);                                   // "text_focused": 0,0 at the top
    EXPECT_EQ(sel(), 0u);
    EXPECT_EQ(first(), 0u);
    reset();
    (void)send(re::EM_SETSEL, 0, static_cast<u64>(-1));    // "setsel_all_focused": scrolled to the end
    EXPECT_GT(first(), 100u);
    reset();
    (void)send(re::EM_SETSEL, static_cast<u64>(-1), 0);    // "setsel_minus1_focused" sel=0,0 first=0
    EXPECT_EQ(sel(), 0u);
    EXPECT_EQ(first(), 0u);
    reset();
    (void)send(re::EM_SETSEL, 0, 0);
    stream(re::SF_TEXT | re::SFF_SELECTION);               // "text_selection_focused": caret after it, scrolled
    EXPECT_EQ(sel(), (5690ull << 16) | 5690ull);
    EXPECT_GT(first(), 100u);
    reset();
    (void)send(0x0008 /*WM_KILLFOCUS*/);
    (void)send(re::EM_SETSEL, 5000, 5000);                 // "setsel_5000_unfocused" first=0
    EXPECT_EQ(first(), 0u);
    (void)send(0x0007);                                    // "refocus": scrolled to the caret
    EXPECT_GT(first(), 100u);
    reset();
    (void)send(0x0008);
    stream(re::SF_TEXT);
    (void)send(0x0007);                                    // "stream_then_focus" sel=0,0 first=0
    EXPECT_EQ(sel(), 0u);
    EXPECT_EQ(first(), 0u);
}

INSTANTIATE_TEST_SUITE_P(GuestBitness, RichEditControlTest, ::testing::Bool());
