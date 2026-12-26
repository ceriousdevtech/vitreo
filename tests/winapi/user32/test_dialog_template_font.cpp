// SPDX-License-Identifier: LGPL-2.1-only
// The font a dialog creates from its template header (DS_SETFONT /
// DS_SHELLFONT), the WM_SETFONT it sends to its procedure and to each
// control, and the base units that font gives. Every expected value is a line
// of tests/oracle_data/dialog_font_probe{32,64}.expected
// (tools/oracle_probe/dialog_font_probe.c, Windows 11; x86 and x64 match).
#include <gtest/gtest.h>
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
using namespace vitreo;
using namespace vitreo::winapi;

namespace {
constexpr u32 kWsPopup = 0x80000000u, kWsCaption = 0x00C00000u, kWsChild = 0x40000000u,
              kWsVisible = 0x10000000u;
constexpr u32 kDsSetFont = 0x40u, kDsShellFont = 0x48u;
constexpr u32 kWmSetFont = 0x0030u, kWmInitDialog = 0x0110u;
constexpr GuestAddr kDlgProc = 0x00600000;

struct Writer {
    std::vector<u8> b;
    void u16v(u16 v) { b.push_back(static_cast<u8>(v)); b.push_back(static_cast<u8>(v >> 8)); }
    void u32v(u32 v) { u16v(static_cast<u16>(v)); u16v(static_cast<u16>(v >> 16)); }
    void str(const std::u16string& s) { for (char16_t c : s) u16v(c); u16v(0); }
    void align4() { while (b.size() % 4) b.push_back(0); }
};

/// The probe's templates: one STATIC (id 100) and one BUTTON (id 101).
std::vector<u8> make_template(bool ex, u32 style, u16 pt, u16 weight, u8 italic, u8 charset,
                              const std::u16string& face) {
    Writer w;
    style |= kWsPopup | kWsCaption;
    if (ex) {
        w.u16v(1); w.u16v(0xFFFF); w.u32v(0); w.u32v(0); w.u32v(style);
        w.u16v(2); w.u16v(10); w.u16v(10); w.u16v(200); w.u16v(100);
        w.u16v(0); w.u16v(0); w.str(u"probe");
        if (style & kDsSetFont) {
            w.u16v(pt); w.u16v(weight); w.u16v(static_cast<u16>(italic | (charset << 8))); w.str(face);
        }
        for (u16 i = 0; i < 2; ++i) {
            w.align4();
            w.u32v(0); w.u32v(0); w.u32v(kWsChild | kWsVisible);
            w.u16v(5); w.u16v(static_cast<u16>(5 + i * 20)); w.u16v(100); w.u16v(14); w.u32v(100u + i);
            w.u16v(0xFFFF); w.u16v(i == 0 ? 0x0082 : 0x0080); w.str(i == 0 ? u"label" : u"button");
            w.u16v(0);
        }
    } else {
        w.u32v(style); w.u32v(0); w.u16v(2); w.u16v(10); w.u16v(10); w.u16v(200); w.u16v(100);
        w.u16v(0); w.u16v(0); w.str(u"probe");
        if (style & kDsSetFont) { w.u16v(pt); w.str(face); }
        for (u16 i = 0; i < 2; ++i) {
            w.align4();
            w.u32v(kWsChild | kWsVisible); w.u32v(0);
            w.u16v(5); w.u16v(static_cast<u16>(5 + i * 20)); w.u16v(100); w.u16v(14);
            w.u16v(static_cast<u16>(100 + i));
            w.u16v(0xFFFF); w.u16v(i == 0 ? 0x0082 : 0x0080); w.str(i == 0 ? u"label" : u"button");
            w.u16v(0);
        }
    }
    return w.b;
}
}  // namespace

class DialogTemplateFont : public ::testing::Test {
protected:
    static constexpr GuestAddr kTemplates = 0x500000;
    GuestMemory memory;
    windowing::HwndManager windows;
    WindowClassManager classes;
    windowing::CocoaBridge bridge;
    windowing::MessageQueue queue;
    HandleTable handles;
    GdiManager gdi{handles};
    DialogManager dialogs{windows, classes, bridge, queue, memory};
    std::vector<u32> proc_messages;
    u64 proc_setfont = 0;
    std::vector<std::pair<windowing::HWND, u64>> control_setfont;

    void SetUp() override {
        ThreadManager::set_current_thread_id(1);
        ASSERT_TRUE(memory.map_region(kTemplates, 0x2000, MemoryProtection::ReadWrite).is_ok());
        dialogs.set_gdi_manager(&gdi);
        dialogs.set_dlgproc_callback([this](windowing::HWND, u32 msg, u64 w, u64, u64) -> u64 {
            proc_messages.push_back(msg);
            if (msg == kWmSetFont) proc_setfont = w;
            return 0;
        });
        dialogs.set_send_message([this](windowing::HWND h, u32 msg, u64 w, u64) -> u64 {
            if (msg == kWmSetFont) control_setfont.emplace_back(h, w);
            return 0;
        });
    }

    windowing::HWND create(const std::vector<u8>& tmpl) {
        proc_messages.clear();
        proc_setfont = 0;
        control_setfont.clear();
        EXPECT_TRUE(memory.write_bytes(kTemplates, tmpl.data(), tmpl.size()).is_ok());
        return dialogs.create_dialog(0, kTemplates, windowing::NULL_HWND, kDlgProc, 0, false,
                                     true, false);
    }

    struct Seen {
        i32 height; i32 weight; u8 italic; u8 charset; std::u16string face;
        i32 base_x; i32 base_y;
    };
    Seen check(windowing::HWND dlg) {
        Seen s{};
        const auto* win = windows.find(dlg);
        EXPECT_NE(win, nullptr);
        if (win == nullptr) return s;
        EXPECT_TRUE(dialogs.dialog_base_units(dlg, s.base_x, s.base_y));
        if (win->hfont == 0) return s;
        const auto* fi = GdiManager::lookup_font(static_cast<Handle>(win->hfont));
        EXPECT_NE(fi, nullptr);
        if (fi == nullptr) return s;
        s.height = fi->height; s.weight = fi->lf_weight; s.italic = fi->italic ? 1 : 0;
        s.charset = fi->char_set; s.face = fi->face_name;
        // setfont_before_init=1 setfont_is_getfont=1
        auto setfont = std::find(proc_messages.begin(), proc_messages.end(), kWmSetFont);
        auto init = std::find(proc_messages.begin(), proc_messages.end(), kWmInitDialog);
        EXPECT_NE(setfont, proc_messages.end());
        EXPECT_LT(setfont, init);
        EXPECT_EQ(proc_setfont, win->hfont);
        // static_font_is_dialog=1 button_font_is_dialog=1
        EXPECT_EQ(control_setfont.size(), 2u);
        for (const auto& [h, f] : control_setfont) EXPECT_EQ(f, win->hfont);
        return s;
    }
};

TEST_F(DialogTemplateFont, NoFontUsesTheSystemBaseUnitsAndSendsNothing) {
    for (const bool ex : {false, true}) {
        // dlg_nofont / ex_nofont: getfont_nonzero=0 mapdialogrect_4x8=8,16
        const auto dlg = create(make_template(ex, 0, 0, 0, 0, 0, u""));
        ASSERT_NE(dlg, windowing::NULL_HWND);
        EXPECT_EQ(windows.find(dlg)->hfont, 0u);
        i32 bx = 0, by = 0;
        ASSERT_TRUE(dialogs.dialog_base_units(dlg, bx, by));
        EXPECT_EQ(bx, 8);
        EXPECT_EQ(by, 16);
        EXPECT_TRUE(std::find(proc_messages.begin(), proc_messages.end(), kWmSetFont) ==
                    proc_messages.end());
        EXPECT_TRUE(control_setfont.empty());
    }
}

TEST_F(DialogTemplateFont, SetFontBuildsTheMeasuredLogFont) {
    // dlg_setfont_msshelldlg_8: height=-11 weight=400 face="MS Shell Dlg", 6,13
    auto s = check(create(make_template(false, kDsSetFont, 8, 0, 0, 0, u"MS Shell Dlg")));
    EXPECT_EQ(s.height, -11);
    EXPECT_EQ(s.weight, 400);
    EXPECT_EQ(s.face, u"MS Shell Dlg");
    EXPECT_EQ(s.base_x, 6);
    EXPECT_EQ(s.base_y, 13);
    // dlg_setfont_msshelldlg_10: height=-13, 8,16
    s = check(create(make_template(false, kDsSetFont, 10, 0, 0, 0, u"MS Shell Dlg")));
    EXPECT_EQ(s.height, -13);
    EXPECT_EQ(s.base_x, 8);
    EXPECT_EQ(s.base_y, 16);
    // ex_setfont_msshelldlg_12: height=-16, 9,20
    s = check(create(make_template(true, kDsSetFont, 12, 400, 0, 1, u"MS Shell Dlg")));
    EXPECT_EQ(s.height, -16);
    EXPECT_EQ(s.base_x, 9);
    EXPECT_EQ(s.base_y, 20);
    // dlg_setfont_tahoma_8: face="Tahoma", 6,13
    s = check(create(make_template(false, kDsSetFont, 8, 0, 0, 0, u"Tahoma")));
    EXPECT_EQ(s.face, u"Tahoma");
    EXPECT_EQ(s.base_x, 6);
    EXPECT_EQ(s.base_y, 13);
    // ex_shellfont_arial_8: face="Arial" (DS_SHELLFONT has no effect), 6,14
    s = check(create(make_template(true, kDsShellFont, 8, 400, 0, 1, u"Arial")));
    EXPECT_EQ(s.face, u"Arial");
    EXPECT_EQ(s.base_x, 6);
    EXPECT_EQ(s.base_y, 14);
}

TEST_F(DialogTemplateFont, ShellFontMapsOnlyExtendedMsShellDlg) {
    // ex_shellfont_msshelldlg_8: face="MS Shell Dlg 2"
    auto s = check(create(make_template(true, kDsShellFont, 8, 400, 0, 1, u"MS Shell Dlg")));
    EXPECT_EQ(s.face, u"MS Shell Dlg 2");
    EXPECT_EQ(s.base_x, 6);
    EXPECT_EQ(s.base_y, 13);
    // dlg_shellfont_msshelldlg_8: a DLGTEMPLATE keeps "MS Shell Dlg"
    s = check(create(make_template(false, kDsShellFont, 8, 0, 0, 0, u"MS Shell Dlg")));
    EXPECT_EQ(s.face, u"MS Shell Dlg");
    // ex_setfont_msshelldlg_8: DS_SETFONT alone keeps it too
    s = check(create(make_template(true, kDsSetFont, 8, 400, 0, 1, u"MS Shell Dlg")));
    EXPECT_EQ(s.face, u"MS Shell Dlg");
}

TEST_F(DialogTemplateFont, WeightIsAlwaysNormalItalicAndCharsetAsMeasured) {
    // ex_shellfont_msshelldlg_8_bold_italic: weight=400 italic=1 charset=0
    auto s = check(create(make_template(true, kDsShellFont, 8, 700, 1, 1, u"MS Shell Dlg")));
    EXPECT_EQ(s.weight, 400);
    EXPECT_EQ(s.italic, 1);
    EXPECT_EQ(s.charset, 0);
    // ex_setfont_tahoma_8_bold: weight=400
    s = check(create(make_template(true, kDsSetFont, 8, 700, 0, 1, u"Tahoma")));
    EXPECT_EQ(s.weight, 400);
    EXPECT_EQ(s.italic, 0);
}

TEST_F(DialogTemplateFont, AnUnknownFaceFallsBackToTheSystemFont) {
    // ex_setfont_nosuchface_8: face="System", mapdialogrect_4x8=8,16
    auto s = check(create(make_template(true, kDsSetFont, 8, 400, 0, 1, u"No Such Face Xyz")));
    EXPECT_EQ(s.face, u"System");
    EXPECT_EQ(s.base_x, 8);
    EXPECT_EQ(s.base_y, 16);
}

TEST_F(DialogTemplateFont, ReplacedDialogProcedureGetsTheNextCreationMessage) {
    // Learn SetWindowLongPtrW DWLP_DLGPROC "sets the new address of the
    // dialog box procedure", and CreateDialogIndirectParamW sends
    // WM_SETFONT then WM_INITDIALOG to the dialog: a procedure that swaps
    // itself out on the first message (an ATL-style thunk) gets
    // WM_INITDIALOG through its replacement, never again itself.
    constexpr GuestAddr kReplacement = 0x00610000;
    std::vector<std::pair<u32, u64>> seen;
    dialogs.set_dlgproc_callback([&](windowing::HWND h, u32 msg, u64, u64, u64 proc) -> u64 {
        seen.emplace_back(msg, proc);
        if (msg == kWmSetFont) {
            auto* win = windows.find(h);
            EXPECT_NE(win, nullptr);
            if (win != nullptr) {
                // As user32's SetWindowLongPtrW(DWLP_DLGPROC) does.
                if (win->wndproc == win->dlgproc) win->wndproc = kReplacement;
                win->dlgproc = kReplacement;
            }
        }
        return 0;
    });
    const auto dlg = create(make_template(false, kDsSetFont, 8, 0, 0, 0, u"MS Shell Dlg"));
    ASSERT_NE(dlg, windowing::NULL_HWND);
    ASSERT_GE(seen.size(), 2u);
    EXPECT_EQ(seen[0].first, kWmSetFont);
    EXPECT_EQ(seen[0].second, kDlgProc);
    auto init = std::find_if(seen.begin(), seen.end(), [](const auto& e) { return e.first == kWmInitDialog; });
    ASSERT_NE(init, seen.end());
    EXPECT_EQ(init->second, kReplacement);
}
