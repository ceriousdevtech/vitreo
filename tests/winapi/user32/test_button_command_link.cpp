// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_button_command_link.cpp
/// @brief comctl32 v6 command links and split buttons: WM_GETDLGCODE,
/// BM_SETSTYLE, BCM_GETIDEALSIZE, the title / note split and the drawn
/// layout, in both bitnesses.
///
/// Expected values come from tools/oracle_probe/button_cmdlink_keys_probe.c
/// (tests/oracle_data/button_cmdlink_keys_probe{64,32}.expected). The
/// dialog codes and BM_SETSTYLE rows are replayed exactly; BCM_GETIDEALSIZE
/// depends on the fonts (Segoe UI is not a host font), so its rows are
/// checked for the rule they show: cx 0 for cxIdeal 0, the 4 pixels a
/// shield saves, WM_SETFONT and BS_DEFCOMMANDLINK changing nothing, an
/// empty title answering cxIdeal x 41, an unbreakable note capping cx at
/// cxIdeal, and cy = 20 + title lines x 21 (+ 1 + note lines x 15) with
/// Windows' Segoe UI line heights; Vitreo's own cy follows the same rule
/// with its GDI's line heights.

#include <gtest/gtest.h>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <vitreo/common.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/user32/painting/command_link.hpp>

#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

constexpr u32 BCM_GETIDEALSIZE = 0x1601, BCM_SETNOTE = 0x1609, BCM_SETSHIELD = 0x160C;
constexpr u32 BM_SETSTYLE = 0xF4, WM_GETDLGCODE = 0x87, WM_SETFONT = 0x30;
constexpr u32 WS_CHILD_VISIBLE = 0x50000000;

std::vector<std::string> expected_lines(bool x64) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) +
                     (x64 ? "/button_cmdlink_keys_probe64.expected" : "/button_cmdlink_keys_probe32.expected"));
    std::vector<std::string> lines;
    for (std::string l; std::getline(in, l);) lines.push_back(l);
    return lines;
}

class CommandLinkTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr OUT = DATA, TEXT = DATA + 0x400;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_common_controls_v6(true);
        lines = expected_lines(x64());
        ASSERT_FALSE(lines.empty());
    }
    bool x64() const { return GetParam(); }

    HWND button(u32 style, const std::wstring& text) {
        WindowData d;
        d.class_name = L"Button";
        d.title = text;
        d.style = WS_CHILD_VISIBLE | style;
        d.parent = HWND_DESKTOP;
        d.rect = {0, 0, 300, 60};
        return hwnd_mgr.create(d);
    }
    u64 send(HWND hwnd, u32 msg, u64 wp, u64 lp) {
        const u64 args[4] = {hwnd, msg, wp, lp};
        for (usize i = 0; i < 4; ++i) {
            if (x64()) {
                u64* gp[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
                *gp[i] = args[i];
            } else {
                EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(args[i])).is_ok());
            }
        }
        impl_SendMessageW(marshaler, msm);
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFF);
    }
    void set_note(HWND b, const std::u16string& note) {
        for (usize i = 0; i <= note.size(); ++i) {
            ASSERT_TRUE(memory.write_u16(TEXT + 2 * i, i < note.size() ? note[i] : 0).is_ok());
        }
        EXPECT_EQ(send(b, BCM_SETNOTE, 0, TEXT), 1u);
    }
    bool ideal(HWND b, i32 in_cx, i32& cx, i32& cy) {
        EXPECT_TRUE(memory.write_u32(OUT, static_cast<u32>(in_cx)).is_ok());
        EXPECT_TRUE(memory.write_u32(OUT + 4, 0).is_ok());
        const u64 r = send(b, BCM_GETIDEALSIZE, 0, OUT);
        cx = static_cast<i32>(memory.read_u32(OUT).value());
        cy = static_cast<i32>(memory.read_u32(OUT + 4).value());
        return r == 1;
    }
    /// Line height of @p text wrapped in @p width (0: unwrapped) in Segoe UI @p h.
    i32 text_height(i32 h, const std::u16string& text, i32 width, bool prefix) {
        const Handle font = gdi.create_font_w(h, 400, false, u"Segoe UI");
        const Handle dc = gdi.create_compatible_dc(0);
        const Handle old = gdi.select_object(dc, font);
        i32 l = 0, t = 0, r = width, b = 0;
        (void)gdi.draw_text_ex(dc, text, l, t, r, b, 0x400 | (width > 0 ? 0x10u : 0u) | (prefix ? 0u : 0x800u),
                               nullptr);
        (void)gdi.select_object(dc, old);
        (void)gdi.delete_dc(dc);
        (void)gdi.delete_object(font);
        return b - t;
    }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    HandleTable handles;
    GdiManager gdi{handles};
    HwndManager hwnd_mgr;
    MessageQueue queue;
    CocoaBridge bridge;
    MessageSendManager msm{hwnd_mgr, queue, bridge};
    std::vector<std::string> lines;
};

// [code]: "code type=e stored=e null=2020 ..." (every value is the MSG-less one).
TEST_P(CommandLinkTest, DialogCodesMatchWindowsV6) {
    int rows = 0;
    for (const std::string& l : lines) {
        unsigned type = 0, stored = 0, null_code = 0;
        if (std::sscanf(l.c_str(), "code type=%x stored=%x null=%x", &type, &stored, &null_code) != 3) continue;
        const HWND b = button(stored, L"x");
        EXPECT_EQ(send(b, WM_GETDLGCODE, 0, 0), null_code) << l;
        ++rows;
    }
    EXPECT_EQ(rows, 16);
}

// [setstyle]: "setstyle from=e -> 0:e 1:f 2:2 ...".
TEST_P(CommandLinkTest, SetStyleKeepsSplitAndCommandLinkKinds) {
    int rows = 0;
    for (const std::string& l : lines) {
        unsigned from = 0;
        if (std::sscanf(l.c_str(), "setstyle from=%x ->", &from) != 1) continue;
        std::istringstream pairs(l.substr(l.find("->") + 2));
        for (std::string p; pairs >> p;) {
            unsigned w = 0, to = 0;
            ASSERT_EQ(std::sscanf(p.c_str(), "%x:%x", &w, &to), 2) << p;
            const HWND b = button(from, L"x");
            EXPECT_EQ(send(b, BM_SETSTYLE, w, 0), 0u);
            EXPECT_EQ(msm.window_data(b)->style & 0xF, to) << l << " w=" << w;
            ++rows;
        }
    }
    EXPECT_EQ(rows, 6 * 16);
}

TEST(CommandLinkText, NoteIsBcmNoteOrTextAfterTheFirstNewline) {
    // Probe [draw] cl_newline: "Install Now\nSecond part" draws the second
    // part as the note; [ideal] t=4 ("Two\nlines") with a BCM note draws that.
    auto t = command_link::split(u"Install Now\nSecond part", u"");
    EXPECT_EQ(t.title, u"Install Now");
    EXPECT_EQ(t.note, u"Second part");
    t = command_link::split(u"Two\nlines", u"A note");
    EXPECT_EQ(t.title, u"Two");
    EXPECT_EQ(t.note, u"A note");
    t = command_link::split(u"&Install Now", u"N&ote");
    EXPECT_EQ(t.title, u"&Install Now");
    EXPECT_EQ(t.note, u"N&ote");
}

// [ideal]: "ideal t=0 n=2 shield=1 in=200 -> r=1 200,57".
TEST_P(CommandLinkTest, IdealSizeFollowsTheMeasuredRule) {
    const std::u16string titles[] = {u"Install Now", u"Customize installation", u"W", u"", u"Two\nlines"};
    const std::u16string notes[] = {u"", u"A note", u"C:\\Users\\owner\\AppData\\Local\\Programs\\Python\\Python314",
                                    u"Line one\nLine two\nLine three"};
    std::map<std::tuple<unsigned, unsigned, int, int>, std::pair<int, int>> win;
    for (const std::string& l : lines) {
        unsigned t = 0, n = 0;
        int shield = 0, in = 0, r = 0, cx = 0, cy = 0;
        if (std::sscanf(l.c_str(), "ideal t=%u n=%u shield=%d in=%d -> r=%d %d,%d", &t, &n, &shield, &in, &r, &cx,
                        &cy) != 7) {
            continue;
        }
        EXPECT_EQ(r, 1) << l;
        win[std::make_tuple(t, n, shield, in)] = {cx, cy};
    }
    ASSERT_EQ(win.size(), 5u * 4u * 2u * 5u);
    const auto W = [&](unsigned t, unsigned n, int sh, int in) { return win[std::make_tuple(t, n, sh, in)]; };
    // Windows' rows show the rule: 21-pixel title lines, 15-pixel note
    // lines, margins 10 + 10 and 1 between; cx 0 for cxIdeal 0; a shield
    // 4 pixels narrower; an empty title cxIdeal x 41.
    EXPECT_EQ(W(0, 0, 0, 0), std::make_pair(0, 20 + 21));
    EXPECT_EQ(W(0, 1, 0, 0), std::make_pair(0, 20 + 21 + 1 + 15));
    EXPECT_EQ(W(0, 3, 0, 0), std::make_pair(0, 20 + 21 + 1 + 3 * 15));
    EXPECT_EQ(W(0, 0, 0, 100).second, 20 + 2 * 21);  // "Install" / "Now"
    EXPECT_EQ(W(0, 0, 1, 500).first, W(0, 0, 0, 500).first - 4);
    EXPECT_EQ(W(0, 2, 0, 200), std::make_pair(200, 57));  // unbreakable note: cx capped
    EXPECT_EQ(W(3, 0, 0, 300), std::make_pair(300, 41));
    EXPECT_EQ(W(3, 2, 1, 500), std::make_pair(500, 41));
    for (const std::string& l : lines) {
        int def = 0, font = 0, n = 0, cx = 0, cy = 0, cx0 = 0, cy0 = 0;
        if (std::sscanf(l.c_str(), "ideal def=%d font=%d n=%d in=300 -> r=1 %d,%d in=0 -> r=1 %d,%d", &def, &font,
                        &n, &cx, &cy, &cx0, &cy0) != 7) {
            continue;
        }
        // Neither BS_DEFCOMMANDLINK nor WM_SETFONT changes the layout.
        EXPECT_EQ(std::make_pair(cx, cy), W(0, static_cast<unsigned>(n), 0, 300)) << l;
        EXPECT_EQ(std::make_pair(cx0, cy0), W(0, static_cast<unsigned>(n), 0, 0)) << l;
    }

    // Vitreo: the same rule with its own GDI's line heights.
    const i32 title_h = text_height(-16, u"Install Now", 0, true);
    const i32 note_h1 = text_height(-12, u"A note", 0, false);
    const i32 note_h3 = text_height(-12, notes[3], 0, false);
    ASSERT_GT(title_h, 0);
    for (unsigned ti = 0; ti < 5; ++ti) {
        for (unsigned ni = 0; ni < 4; ++ni) {
            for (int shield = 0; shield < 2; ++shield) {
                const HWND b = button(0xE, std::wstring(titles[ti].begin(), titles[ti].end()));
                if (!notes[ni].empty()) set_note(b, notes[ni]);
                if (shield) (void)send(b, BCM_SETSHIELD, 0, 1);
                for (int in : {0, 300, 500}) {
                    SCOPED_TRACE(testing::Message() << "t=" << ti << " n=" << ni << " shield=" << shield
                                                    << " in=" << in);
                    i32 cx = -1, cy = -1;
                    const bool ok = ideal(b, in, cx, cy);
                    if (ti == 3) {
                        if (ni == 3) {
                            EXPECT_FALSE(ok);  // unmeasured: logged UNIMPLEMENTED
                            continue;
                        }
                        EXPECT_TRUE(ok);
                        EXPECT_EQ(std::make_pair(cx, cy), W(ti, ni, shield, in));
                        continue;
                    }
                    ASSERT_TRUE(ok);
                    if (in == 0) EXPECT_EQ(cx, 0);
                    else EXPECT_LE(cx, in);
                    // Unwrapped (in 0) heights: one title line plus the note's lines.
                    if (in == 0 && ti != 4) {
                        const i32 note = ni == 0 ? 0 : 1 + (ni == 3 ? note_h3 : note_h1);
                        EXPECT_EQ(cy, 20 + title_h + note);
                    }
                }
                // A shield is 4 pixels narrower when nothing is capped.
                if (shield) {
                    const HWND plain = button(0xE, std::wstring(titles[ti].begin(), titles[ti].end()));
                    if (!notes[ni].empty()) set_note(plain, notes[ni]);
                    i32 a = 0, ay = 0, s = 0, sy = 0;
                    if (ti != 3 && ideal(plain, 2000, a, ay) && ideal(b, 2000, s, sy)) EXPECT_EQ(s, a - 4);
                }
            }
        }
    }
    // WM_SETFONT does not change the layout.
    const HWND b = button(0xF, L"Install Now");
    i32 cx1 = 0, cy1 = 0, cx2 = 0, cy2 = 0;
    ASSERT_TRUE(ideal(b, 300, cx1, cy1));
    const Handle big = gdi.create_font_w(-15, 700, false, u"Arial");
    (void)send(b, WM_SETFONT, big, 0);
    msm.window_data(b)->hfont = big;
    ASSERT_TRUE(ideal(b, 300, cx2, cy2));
    EXPECT_EQ(std::make_pair(cx1, cy1), std::make_pair(cx2, cy2));
}

INSTANTIATE_TEST_SUITE_P(Bitness, CommandLinkTest, ::testing::Values(false, true),
                         [](const testing::TestParamInfo<bool>& p) { return p.param ? "x64" : "x86"; });

}  // namespace
