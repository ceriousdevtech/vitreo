// SPDX-License-Identifier: LGPL-2.1-only
// The dialog box keyboard interface and the styles the dialog manager stores.
// Expected values: tests/oracle_data/dialog_keyboard_probe{32,64}.expected
// (tools/oracle_probe/dialog_keyboard_probe.c on Windows 11, x86 = x64) and
// WinUser.h constants.
#include <gtest/gtest.h>
#include <fstream>
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/dialogs/dialog_codes.hpp"
#include "winapi/user32/dialogs/dialog_ui_state.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "core/memory/guest_memory.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"

#include <map>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using windowing::HWND;
using windowing::NULL_HWND;

namespace {
constexpr u32 kChild = 0x40000000u, kVisible = 0x10000000u, kPopup = 0x80000000u;
constexpr u32 kTab = 0x00010000u, kGroup = 0x00020000u, kDisabled = 0x08000000u;
constexpr u32 kCaption = 0x00C00000u, kSysMenu = 0x00080000u, kBorder = 0x00800000u;
constexpr u32 kWmKeyDown = 0x0100, kWmCommand = 0x0111;

u32 code(dlg::PredefinedClass c, u32 style, bool has_msg = false, u32 msg = 0, u64 vk = 0) {
    u32 out = 0xFFFFFFFFu;
    EXPECT_TRUE(dlg::predefined_dlg_code(c, style, has_msg, msg, vk, out));
    return out;
}
} // namespace

// ---- C: WM_GETDLGCODE of the predefined controls ----------------------------

TEST(DialogCodes, ButtonsByType) {
    using dlg::PredefinedClass;
    EXPECT_EQ(code(PredefinedClass::Button, 0x0), 0x2020u);   // C button_push
    EXPECT_EQ(code(PredefinedClass::Button, 0x1), 0x2010u);   // button_def
    EXPECT_EQ(code(PredefinedClass::Button, 0x2), 0x2000u);   // button_check
    EXPECT_EQ(code(PredefinedClass::Button, 0x3), 0x2000u);   // button_autocheck
    EXPECT_EQ(code(PredefinedClass::Button, 0x4), 0x2040u);   // button_radio
    EXPECT_EQ(code(PredefinedClass::Button, 0x5), 0x2000u);   // button_3state
    EXPECT_EQ(code(PredefinedClass::Button, 0x6), 0x2000u);   // button_auto3state
    EXPECT_EQ(code(PredefinedClass::Button, 0x7), 0x0100u);   // button_group
    EXPECT_EQ(code(PredefinedClass::Button, 0x8), 0x2020u);   // button_user
    EXPECT_EQ(code(PredefinedClass::Button, 0x9), 0x2040u);   // button_autoradio
    EXPECT_EQ(code(PredefinedClass::Button, 0xA), 0x2020u);   // button_pushbox
    EXPECT_EQ(code(PredefinedClass::Button, 0xB), 0x2000u);   // button_owner
    EXPECT_EQ(code(PredefinedClass::Button, 0xF), 0x2000u);   // button_type_f
    // The MSG never changes a button's answer.
    EXPECT_EQ(code(PredefinedClass::Button, 0x0, true, kWmKeyDown, 0x0D), 0x2020u);
}

TEST(DialogCodes, EditStaticListScrollCombo) {
    using dlg::PredefinedClass;
    EXPECT_EQ(code(PredefinedClass::Edit, 0x0000), 0x89u);
    EXPECT_EQ(code(PredefinedClass::Edit, 0x1000), 0x89u);           // ES_WANTRETURN alone
    EXPECT_EQ(code(PredefinedClass::Edit, 0x0004), 0x8Du);           // ES_MULTILINE
    EXPECT_EQ(code(PredefinedClass::Edit, 0x1004, true, kWmKeyDown, 0x0D), 0x8Du);
    EXPECT_EQ(code(PredefinedClass::Edit, 0x0804), 0x8Du);           // multiline read-only
    EXPECT_EQ(code(PredefinedClass::Static, 0x0003), 0x100u);
    EXPECT_EQ(code(PredefinedClass::ListBox, 0x0400), 0x81u);
    EXPECT_EQ(code(PredefinedClass::ScrollBar, 0x0008), 0x01u);
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x2), 0x81u);
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x2, true, kWmKeyDown, 0x0D), 0x81u);
    // C combo_simple: ret / esc key-downs add DLGC_WANTMESSAGE.
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x1), 0x81u);
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x1, true, kWmKeyDown, 0x0D), 0x85u);
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x1, true, kWmKeyDown, 0x1B), 0x85u);
    EXPECT_EQ(code(PredefinedClass::ComboBox, 0x1, true, kWmKeyDown, 0x09), 0x81u);
    u32 none = 0;
    EXPECT_FALSE(dlg::predefined_dlg_code(PredefinedClass::None, 0, false, 0, 0, none));
    EXPECT_EQ(dlg::predefined_class(L"bUtToN"), PredefinedClass::Button);
}

// ---- S / R: stored styles -------------------------------------------------

TEST(DialogStyles, DialogWindows) {
    const auto stored = [](u32 style, u32 ex) {
        const bool child = (style & kChild) != 0;
        style |= 0x40;  // DS_SETFONT, as every probe template
        dlg::dialog_window_styles(child, style, ex);
        dlg::create_window_style_rules(child, style, ex);
        return std::pair<u32, u32>{style, ex};
    };
    EXPECT_EQ(stored(kPopup | kCaption | kSysMenu | 0x80, 0), (std::pair<u32, u32>{0x84c800c4u, 0x00010101u}));
    EXPECT_EQ(stored(kPopup, 0), (std::pair<u32, u32>{0x84000044u, 0x00010000u}));
    EXPECT_EQ(stored(kPopup | kCaption, 0), (std::pair<u32, u32>{0x84c00044u, 0x00010100u}));
    EXPECT_EQ(stored(kPopup | kCaption | 0x2000, 0), (std::pair<u32, u32>{0x84c02044u, 0x00010500u}));
    EXPECT_EQ(stored(kPopup | 0x2000, 0), (std::pair<u32, u32>{0x84002044u, 0x00010400u}));
    EXPECT_EQ(stored(kPopup | kCaption | kSysMenu | 0x80 | 0x2000, 0),
              (std::pair<u32, u32>{0x84c820c4u, 0x00010501u}));      // the property sheet frame
    EXPECT_EQ(stored(0x00CF0000u, 0), (std::pair<u32, u32>{0x04cf0044u, 0x00010100u}));
    EXPECT_EQ(stored(0, 0), (std::pair<u32, u32>{0x04c00044u, 0x00010100u}));
    EXPECT_EQ(stored(kPopup | 0x00040000u, 0), (std::pair<u32, u32>{0x84040044u, 0x00010100u}));
    EXPECT_EQ(stored(kPopup | kCaption | 0x80, 0x80), (std::pair<u32, u32>{0x84c000c4u, 0x00010181u}));
    EXPECT_EQ(stored(kPopup | 0x00040000u, 0x00020000u), (std::pair<u32, u32>{0x84040044u, 0x00030000u}));
    EXPECT_EQ(stored(kPopup | kCaption | 0x2, 0), (std::pair<u32, u32>{0x84c00046u, 0x00010108u}));
    EXPECT_EQ(stored(kChild, 0), (std::pair<u32, u32>{0x40000044u, 0x00000000u}));
    EXPECT_EQ(stored(kChild | 0x400, 0), (std::pair<u32, u32>{0x40000444u, 0x00010000u}));
    EXPECT_EQ(stored(kChild | 0x400 | kCaption | kSysMenu | 0x80, 0),
              (std::pair<u32, u32>{0x400004c4u, 0x00010101u}));
    EXPECT_EQ(stored(kPopup | 0x400 | kCaption, 0), (std::pair<u32, u32>{0x84000444u, 0x00010000u}));
    EXPECT_EQ(stored(kChild | 0x2000, 0), (std::pair<u32, u32>{0x40002044u, 0x00000400u}));
    EXPECT_EQ(stored(kChild | 0x80, 0), (std::pair<u32, u32>{0x400000c4u, 0x00000101u}));
}

TEST(DialogStyles, TemplateControls) {
    using dlg::PredefinedClass;
    const auto stored = [](PredefinedClass c, u32 style, u32 ex) {
        style |= kChild | kVisible;
        dlg::dialog_item_styles(c, style, ex);
        return std::pair<u32, u32>{style, ex};
    };
    // S modalframe ctl 1..8, R border ctl 1..7.
    EXPECT_EQ(stored(PredefinedClass::Button, kTab, 0), (std::pair<u32, u32>{0x50010000u, 0x4u}));
    EXPECT_EQ(stored(PredefinedClass::Edit, kTab | kBorder | 0x80, 0), (std::pair<u32, u32>{0x50010080u, 0x204u}));
    EXPECT_EQ(stored(PredefinedClass::Static, 0x1000, 0), (std::pair<u32, u32>{0x50001000u, 0x20004u}));
    EXPECT_EQ(stored(PredefinedClass::Static, 0x10, 0), (std::pair<u32, u32>{0x50000010u, 0x20004u}));
    // S cw_static_etchedvert / cw_static_etchedframe.
    EXPECT_EQ(stored(PredefinedClass::Static, 0x11, 0), (std::pair<u32, u32>{0x50000011u, 0x20004u}));
    EXPECT_EQ(stored(PredefinedClass::Static, 0x12, 0), (std::pair<u32, u32>{0x50000012u, 0x4u}));
    EXPECT_EQ(stored(PredefinedClass::ListBox, kBorder | 0x1, 0), (std::pair<u32, u32>{0x50000001u, 0x204u}));
    EXPECT_EQ(stored(PredefinedClass::Edit, kTab, 0x200), (std::pair<u32, u32>{0x50010000u, 0x204u}));
    EXPECT_EQ(stored(PredefinedClass::Static, 0, 0x20020), (std::pair<u32, u32>{0x50000000u, 0x20024u}));
    EXPECT_EQ(stored(PredefinedClass::ComboBox, kBorder | 0x2, 0), (std::pair<u32, u32>{0x50000002u, 0x4u}));
    EXPECT_EQ(stored(PredefinedClass::Static, kBorder, 0), (std::pair<u32, u32>{0x50000000u, 0x204u}));
    EXPECT_EQ(stored(PredefinedClass::ScrollBar, kBorder, 0), (std::pair<u32, u32>{0x50000000u, 0x204u}));
    EXPECT_EQ(stored(PredefinedClass::Edit, kBorder | 0x00400000u, 0), (std::pair<u32, u32>{0x50400000u, 0x304u}));
}

// ---- N / R: GetNextDlgTabItem / GetNextDlgGroupItem --------------------------

class DialogNavigation : public ::testing::Test {
protected:
    GuestMemory memory;
    windowing::HwndManager windows;
    WindowClassManager classes;
    windowing::CocoaBridge bridge;
    windowing::MessageQueue queue;
    DialogManager dialogs{windows, classes, bridge, queue, memory};
    HWND dlg = NULL_HWND, child = NULL_HWND, other = NULL_HWND;
    std::map<u32, HWND> ids;

    HWND make(HWND parent, u32 id, u32 style, u32 ex = 0, const wchar_t* cls = L"Button") {
        windowing::WindowData d;
        d.parent = parent;
        d.style = style | kChild;
        d.ex_style = ex;
        d.ctrl_id = id;
        d.class_name = cls;
        d.visible = (style & kVisible) != 0;
        d.enabled = (style & kDisabled) == 0;
        const HWND h = windows.create(d);
        ids[id] = h;
        return h;
    }
    u32 id_of(HWND h) {
        if (h == NULL_HWND) return 0;
        if (h == child) return 9999;
        const auto* w = windows.find(h);
        return w ? w->ctrl_id : 0xFFFFFFFFu;
    }

    void SetUp() override {
        ThreadManager::set_current_thread_id(1);
        windowing::WindowData top;
        top.style = kPopup | kVisible | kCaption;
        top.ex_style = 0x10000;
        top.is_dialog = true;
        dlg = windows.create(top);
        windowing::WindowData o;
        o.style = kPopup | kVisible;
        other = windows.create(o);
        // tools/oracle_probe/dialog_keyboard_probe.c nav_template().
        make(dlg, 10, kVisible | kGroup, 0, L"Static");
        make(dlg, 11, kVisible | kTab, 0, L"Edit");
        make(dlg, 12, kVisible | kTab | kGroup | 0x9);
        make(dlg, 13, kVisible | 0x9);
        make(dlg, 14, kVisible | kDisabled | 0x9);
        make(dlg, 15, 0x9);
        make(dlg, 16, kVisible | 0x9);
        make(dlg, 17, kVisible | kTab | kGroup | 0x3);
        make(dlg, 18, kVisible | kTab | kDisabled);
        make(dlg, 19, kVisible | kTab | kGroup | 0x1);
        make(dlg, 20, kVisible | kTab);
        windowing::WindowData c;
        c.parent = dlg;
        c.style = kChild | kVisible | 0x444;
        c.ex_style = 0x10000;
        c.is_dialog = true;
        c.visible = true;
        child = windows.create(c);
        make(child, 30, kVisible | kTab | kGroup, 0, L"Edit");
        make(child, 31, kVisible | kTab);
    }
    void expect(HWND from, u32 tab, u32 tabprev, u32 grp, u32 grpprev) {
        SCOPED_TRACE(id_of(from));
        EXPECT_EQ(id_of(dialogs.next_tab_item(dlg, from, false)), tab);
        EXPECT_EQ(id_of(dialogs.next_tab_item(dlg, from, true)), tabprev);
        EXPECT_EQ(id_of(dialogs.next_group_item(dlg, from, false)), grp);
        EXPECT_EQ(id_of(dialogs.next_group_item(dlg, from, true)), grpprev);
    }
};

TEST_F(DialogNavigation, MatchesTheWindowsWalk) {
    // N null .. N other (dialog_keyboard_probe64.expected).
    expect(NULL_HWND, 11, 0, 10, 0);
    expect(ids[10], 11, 31, 11, 11);
    expect(ids[11], 12, 31, 10, 10);
    expect(ids[12], 17, 11, 13, 16);
    expect(ids[13], 17, 12, 16, 12);
    expect(ids[14], 17, 12, 16, 13);
    expect(ids[15], 17, 12, 16, 13);
    expect(ids[16], 17, 12, 12, 13);
    expect(ids[17], 19, 12, 17, 17);
    expect(ids[18], 19, 17, 17, 17);
    expect(ids[19], 20, 17, 20, 20);
    expect(ids[20], 30, 19, 19, 19);
    expect(ids[30], 31, 20, 31, 31);
    expect(ids[31], 11, 30, 30, 30);
    expect(child, 11, 31, 30, 31);
    expect(dlg, 11, 0, 10, 0);
    expect(other, 11, 0, 10, 0);
}

TEST_F(DialogNavigation, ChildWithoutControlParentIsOneControl) {
    windows.find(child)->ex_style &= ~0x10000u;
    expect(ids[20], 11, 19, 9999, 19);   // N noctlparent_i20
    expect(ids[30], 11, 20, 19, 20);     // N noctlparent_c30
}

TEST_F(DialogNavigation, BadDialogHandle) {
    set_last_error(0xDEAD);
    EXPECT_EQ(dialogs.next_tab_item(static_cast<HWND>(0x1234), NULL_HWND, false), NULL_HWND);
    EXPECT_EQ(get_last_error(), 0x578u);   // N invalid_dlg
    set_last_error(0xDEAD);
    EXPECT_EQ(dialogs.next_group_item(NULL_HWND, NULL_HWND, false), NULL_HWND);
    EXPECT_EQ(get_last_error(), 0x578u);
    set_last_error(0xDEAD);
    (void)dialogs.next_tab_item(dlg, ids[11], false);
    EXPECT_EQ(get_last_error(), 0xDEADu);  // success leaves the last error
}

TEST_F(DialogNavigation, NoTabStops) {
    // R notab_*: static 100, edit 101, disabled tab stop 102.
    windowing::WindowData top;
    top.style = kPopup | kVisible;
    top.is_dialog = true;
    dlg = windows.create(top);
    make(dlg, 100, kVisible, 0, L"Static");
    make(dlg, 101, kVisible, 0, L"Edit");
    make(dlg, 102, kVisible | kTab | kDisabled);
    expect(NULL_HWND, 100, 0, 100, 0);
    expect(ids[100], 100, 100, 101, 101);
    expect(ids[101], 101, 101, 100, 100);
    EXPECT_EQ(id_of(dialogs.initial_focus_control(dlg)), 100u);  // R INITDIALOG wparam=100
}

TEST_F(DialogNavigation, InitDialogFocusControl) {
    EXPECT_EQ(id_of(dialogs.initial_focus_control(dlg)), 11u);
    EXPECT_EQ(dialogs.initial_focus_control(child), NULL_HWND);   // N child INITDIALOG wparam=0
}

// ---- K / R: Enter and Esc --------------------------------------------------

TEST_F(DialogNavigation, EnterAndEscapeSendCommands) {
    std::vector<std::pair<u64, u64>> commands;
    u64 defid = (u64{dlg::DC_HASDEFID} << 16) | 19;
    dialogs.set_send_message([&](HWND h, u32 msg, u64 w, u64 l) -> u64 {
        if (msg == kWmCommand && h == dlg) commands.emplace_back(w, l);
        if (msg == dlg::DM_GETDEFID) return defid;
        if (msg == dlg::WM_GETDLGCODE) {
            const auto* win = windows.find(h);
            u32 c = 0;
            if (win && dlg::predefined_dlg_code(dlg::predefined_class(win->class_name), win->style,
                                                false, 0, 0, c)) {
                return c;
            }
        }
        return 0;
    });
    windowing::MSG msg{};
    msg.hwnd = ids[20];
    msg.message = kWmKeyDown;
    msg.wParam = dlg::VK_RETURN;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands[0].first, 19u);                              // BN_CLICKED, id 19
    EXPECT_EQ(commands[0].second, static_cast<u64>(ids[19]));
    // A disabled default control: nothing (K enter_default_disabled).
    windows.find(ids[19])->enabled = false;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
    EXPECT_EQ(commands.size(), 1u);
    // A default id no control has: the command, lParam NULL (R missing_defid_enter).
    defid = (u64{dlg::DC_HASDEFID} << 16) | 555;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
    ASSERT_EQ(commands.size(), 2u);
    EXPECT_EQ(commands[1].first, 555u);
    EXPECT_EQ(commands[1].second, 0u);
    // Esc without an IDCANCEL control: IDCANCEL, lParam NULL (R nocancel_esc).
    msg.wParam = dlg::VK_ESCAPE;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
    ASSERT_EQ(commands.size(), 3u);
    EXPECT_EQ(commands[2].first, 2u);
    EXPECT_EQ(commands[2].second, 0u);
    // A multiline edit wants every key: dispatched, no command.
    windows.find(ids[11])->style |= dlg::ES_MULTILINE;
    msg.hwnd = ids[11];
    msg.wParam = dlg::VK_RETURN;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
    EXPECT_EQ(commands.size(), 3u);
    // Windows outside the dialog, and no dialog: FALSE (K user5_to_other,
    // direct_null_dlg, direct_msg_hwnd_null).
    msg.hwnd = other;
    EXPECT_FALSE(dialogs.is_dialog_message(dlg, msg, 0, false));
    msg.hwnd = NULL_HWND;
    EXPECT_FALSE(dialogs.is_dialog_message(dlg, msg, 0, false));
    msg.hwnd = ids[20];
    EXPECT_FALSE(dialogs.is_dialog_message(NULL_HWND, msg, 0, false));
    // Any other message of the dialog is consumed (K user5_to_dialog).
    msg.hwnd = dlg;
    msg.message = 0x0405;
    EXPECT_TRUE(dialogs.is_dialog_message(dlg, msg, 0, false));
}

// ENTER when the focus is the default push button: its own WM_COMMAND, no
// DM_GETDEFID; otherwise DM_GETDEFID (0 outside a dialog) and IDOK with no
// control. tests/oracle_data/button_cmdlink_keys_probe64.expected [enter]
// (a plain top-level window, comctl32 v6): setfocus_cmdlink / setfocus_push
// send "frame COMMAND id=1 code=0 ctl=0" after "frame DM_GETDEFID -> 0";
// tab_to_cmdlink (BS_DEFCOMMANDLINK) and setfocus_defpush send their own id.
TEST_F(DialogNavigation, EnterOnTheDefaultPushButtonClicksIt) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/button_cmdlink_keys_probe64.expected");
    std::map<std::string, std::vector<std::string>> steps;
    std::string step;
    for (std::string l; std::getline(in, l);) {
        if (l.rfind(" step ", 0) == 0) step = l.substr(6);
        else if (!step.empty() && (l.find("frame COMMAND") != std::string::npos ||
                                   l.find("frame DM_GETDEFID") != std::string::npos)) {
            steps[step].push_back(l.substr(l.find("frame ")));
        }
    }
    ASSERT_FALSE(steps.empty());
    windowing::WindowData f;
    f.style = kPopup | kVisible | kCaption;
    const HWND frame = windows.create(f);  // not a dialog
    const HWND push = make(frame, 100, kVisible | kTab | 0x0);
    const HWND link = make(frame, 101, kVisible | kTab | 0xE);
    const HWND defpush = make(frame, 102, kVisible | kTab | 0x1);
    std::vector<std::string> seen;
    dialogs.set_send_message([&](HWND h, u32 msg, u64 w, u64 l) -> u64 {
        if (h == frame && msg == kWmCommand) {
            const auto* c = windows.find(static_cast<HWND>(l));
            seen.push_back("frame COMMAND id=" + std::to_string(w & 0xFFFF) + " code=" +
                           std::to_string(w >> 16) + " ctl=" + std::to_string(c ? c->ctrl_id : 0));
        }
        if (h == frame && msg == dlg::DM_GETDEFID) {
            seen.push_back("frame DM_GETDEFID -> 00000000");
            return 0;
        }
        if (msg == dlg::WM_GETDLGCODE) {
            const auto* win = windows.find(h);
            u32 c = 0;
            if (win && dlg::predefined_dlg_code(dlg::predefined_class(win->class_name), win->style, false, 0, 0, c,
                                                /*common_controls_v6=*/true)) {
                return c;
            }
        }
        return 0;
    });
    const auto press = [&](HWND focus) {
        seen.clear();
        windowing::MSG msg{};
        msg.hwnd = focus;
        msg.message = kWmKeyDown;
        msg.wParam = dlg::VK_RETURN;
        EXPECT_TRUE(dialogs.is_dialog_message(frame, msg, 0, false));
        return seen;
    };
    EXPECT_EQ(press(push), steps["setfocus_push"]);
    EXPECT_EQ(press(link), steps["setfocus_cmdlink"]);
    EXPECT_EQ(press(defpush), steps["setfocus_defpush"]);
    windows.find(link)->style = (windows.find(link)->style & ~0xFu) | 0xF;  // what Tab made it
    EXPECT_EQ(press(link), steps["tab_to_cmdlink"]);
}

// Alt+mnemonic with the focus in a multiline edit (DLGC_WANTALLKEYS): the
// dialog still takes the WM_SYSCHAR and presses the push button
// (button_cmdlink_keys_probe64.expected [dlgedit] alt_y_in_edit /
// alt_n_in_edit: BM_SETSTATE 1, 0, then "dlg COMMAND id=6 code=0 ctl=6");
// a plain WM_CHAR goes to the edit (char_y_in_edit: no command).
TEST_F(DialogNavigation, AltMnemonicWorksFromAMultilineEdit) {
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/button_cmdlink_keys_probe64.expected");
    std::map<std::string, std::vector<std::string>> steps;
    std::string step;
    bool section = false;
    for (std::string l; std::getline(in, l);) {
        if (l == "[dlgedit]") { section = true; continue; }
        if (section && !l.empty() && l[0] == '[') break;
        if (!section) continue;
        if (l.rfind(" step ", 0) == 0) step = l.substr(6, l.find(' ', 6) - 6);
        else if (l.find("dlg COMMAND") != std::string::npos) steps[step].push_back(l.substr(l.find("dlg ")));
    }
    ASSERT_EQ(steps["alt_y_in_edit"].size(), 1u);
    windowing::WindowData top;
    top.style = kPopup | kVisible | kCaption;
    top.is_dialog = true;
    const HWND d = windows.create(top);
    const HWND edit = make(d, 2100, kVisible | kTab | dlg::ES_MULTILINE | 0x0800 /* ES_READONLY */, 0, L"Edit");
    windows.find(make(d, 6, kVisible | kTab | 0x1))->title = L"&Yes";
    windows.find(make(d, 7, kVisible | kTab | 0x0))->title = L"&No";
    std::vector<std::string> seen;
    dialogs.set_send_message([&](HWND h, u32 msg, u64 w, u64 l) -> u64 {
        if (h == d && msg == kWmCommand) {
            const auto* c = windows.find(static_cast<HWND>(l));
            seen.push_back("dlg COMMAND id=" + std::to_string(w & 0xFFFF) + " code=" + std::to_string(w >> 16) +
                           " ctl=" + std::to_string(c ? c->ctrl_id : 0));
        }
        if (msg == dlg::WM_GETDLGCODE) {
            const auto* win = windows.find(h);
            u32 c = 0;
            if (win && dlg::predefined_dlg_code(dlg::predefined_class(win->class_name), win->style, false, 0, 0, c)) {
                return c;
            }
        }
        if (msg == 0x000D /* WM_GETTEXT */) return 0;
        return 0;
    });
    const auto press = [&](u32 message, u64 ch) {
        seen.clear();
        windowing::MSG msg{};
        msg.hwnd = edit;
        msg.message = message;
        msg.wParam = ch;
        EXPECT_TRUE(dialogs.is_dialog_message(d, msg, 0, false));
        return seen;
    };
    EXPECT_EQ(press(0x0106 /* WM_SYSCHAR */, 'y'), steps["alt_y_in_edit"]);
    EXPECT_EQ(press(0x0106, 'n'), steps["alt_n_in_edit"]);
    EXPECT_EQ(press(0x0102 /* WM_CHAR */, 'y'), steps["char_y_in_edit"]);
}

// A DS_CONTROL page pumped through IsDialogMessage(page, ...) uses its parent
// dialog's keyboard interface (Learn DS_CONTROL): ENTER on a page control
// asks the outer dialog for DM_GETDEFID and clicks its default push button.
TEST_F(DialogNavigation, EnterInAControlPageClicksTheOuterDefault) {
    std::vector<std::pair<HWND, u64>> commands;
    std::vector<HWND> defid_asked;
    dialogs.set_send_message([&](HWND h, u32 msg, u64 w, u64) -> u64 {
        if (msg == kWmCommand) commands.emplace_back(h, w);
        if (msg == dlg::DM_GETDEFID) {
            defid_asked.push_back(h);
            return (u64{dlg::DC_HASDEFID} << 16) | 19;
        }
        return 0;
    });
    windowing::MSG msg{};
    msg.hwnd = ids[31];
    msg.message = kWmKeyDown;
    msg.wParam = dlg::VK_RETURN;
    EXPECT_TRUE(dialogs.is_dialog_message(child, msg, 0, false));
    ASSERT_EQ(defid_asked.size(), 1u);
    EXPECT_EQ(defid_asked[0], dlg);
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands[0].first, dlg);
    EXPECT_EQ(commands[0].second, 19u);
    // A message for a window outside the page is still not the page's.
    msg.hwnd = ids[20];
    EXPECT_FALSE(dialogs.is_dialog_message(child, msg, 0, false));
}

// ---- U: UI state -----------------------------------------------------------

TEST_F(DialogNavigation, UiStateChangesTravelUpThenDown) {
    std::vector<std::pair<HWND, u32>> sent;
    UiStateSend send;
    send = [&](HWND h, u32 msg, u64 w, u64) -> u64 {
        sent.emplace_back(h, msg);
        u64 r = 0;
        (void)ui_state_message(windows, send, h, msg, w, r);
        return r;
    };
    const HWND edit = ids[11];
    u64 r = 1;
    // U ctl_clear_focus: nothing to clear, nothing sent.
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (1u << 16) | 2u, r));
    EXPECT_EQ(r, 0u);
    EXPECT_TRUE(sent.empty());
    // U ctl_set_both: to the parent, then WM_UPDATEUISTATE down the tree.
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (3u << 16) | 1u, r));
    ASSERT_GE(sent.size(), 3u);
    EXPECT_EQ(sent[0], (std::pair<HWND, u32>{dlg, dlg::WM_CHANGEUISTATE}));
    EXPECT_EQ(sent[1], (std::pair<HWND, u32>{dlg, dlg::WM_UPDATEUISTATE}));
    EXPECT_EQ(windows.find(dlg)->ui_state, 3u);
    EXPECT_EQ(windows.find(edit)->ui_state, 3u);
    EXPECT_EQ(windows.find(ids[31])->ui_state, 3u);   // grandchild too
    ui_state_message(windows, send, ids[19], dlg::WM_QUERYUISTATE, 0, r);
    EXPECT_EQ(r, 3u);
    // U ctl_set_again: no change, nothing sent.
    sent.clear();
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (3u << 16) | 1u, r));
    EXPECT_TRUE(sent.empty());
    // U ctl_initialize: UIS_CLEAR of both.
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, 3u, r));
    ASSERT_FALSE(sent.empty());
    EXPECT_EQ(sent[0], (std::pair<HWND, u32>{dlg, dlg::WM_CHANGEUISTATE}));
    EXPECT_EQ(windows.find(dlg)->ui_state, 0u);
    // U ctl_set_active, ctl_bad_action, ctl_bad_flags.
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (4u << 16) | 1u, r));
    EXPECT_EQ(windows.find(dlg)->ui_state, 4u);
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (1u << 16) | 7u, r));
    EXPECT_TRUE(ui_state_message(windows, send, edit, dlg::WM_CHANGEUISTATE, (0x10u << 16) | 2u, r));
    EXPECT_EQ(windows.find(dlg)->ui_state, 4u);
    // U update_direct: clear 3 from 4 leaves 4.
    EXPECT_TRUE(ui_state_message(windows, send, dlg, dlg::WM_UPDATEUISTATE, (3u << 16) | 2u, r));
    EXPECT_EQ(windows.find(dlg)->ui_state, 4u);
    EXPECT_FALSE(ui_state_message(windows, send, dlg, 0x0400, 0, r));
}
