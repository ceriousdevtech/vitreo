// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_popup_menu.cpp
/// @brief TrackPopupMenu / TrackPopupMenuEx: the owner's notifications and
/// the outcome (PopupMenuSequence), the placement rule (popup_menu_place) and
/// the parameter failures. Every expected value is Windows 11's, from
/// tests/oracle_data/menu_track_probe{32,64}.expected (x86 = x64), which the
/// first test checks still says so.

#include "user32_ext_thunk_harness.hpp"

#include <winapi/user32/menus/popup_menu_sequence.hpp>
#include <windowing/contracts/popup_menu.hpp>

#include <fstream>
#include <sstream>

namespace {

using Note = PopupMenuSequence::Note;
namespace pm = winapi::popup_menu;

constexpr u32 kRoot = 0x100, kSub = 0x200;

std::string expected_file(const char* name) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/user32/")) + "/oracle_data/" + name;
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// The owner's messages of one probe scenario, WM_ENTERIDLE left out.
std::vector<std::string> scenario(const std::string& text, const std::string& name) {
    std::vector<std::string> out;
    std::istringstream in(text);
    std::string line;
    bool inside = false;
    while (std::getline(in, line)) {
        if (line.rfind("== ", 0) == 0) {
            inside = line.rfind("== " + name + " flags=", 0) == 0;
            continue;
        }
        if (!inside || line.find("WM_ENTERIDLE") != std::string::npos ||
            line.find("(x") != std::string::npos) {
            continue;
        }
        out.push_back(line.substr(line.find_first_not_of(' ')));
    }
    return out;
}

/// Notes rendered the way the probe prints the owner's messages.
std::string render(const Note& n) {
    const auto menu = [](u64 h) -> std::string {
        return h == kRoot ? "root" : h == kSub ? "sub" : h == 0 ? "NULL" : "?";
    };
    char b[160];
    if (n.kind == Note::Kind::ReleaseCapture) return "WM_CAPTURECHANGED";
    switch (n.msg) {
    case pm::WM_ENTERMENULOOP: std::snprintf(b, sizeof b, "WM_ENTERMENULOOP w=%llu", (unsigned long long)n.wparam); break;
    case pm::WM_EXITMENULOOP: std::snprintf(b, sizeof b, "WM_EXITMENULOOP w=%llu", (unsigned long long)n.wparam); break;
    case pm::WM_INITMENU: std::snprintf(b, sizeof b, "WM_INITMENU menu=%s", menu(n.wparam).c_str()); break;
    case pm::WM_INITMENUPOPUP:
        std::snprintf(b, sizeof b, "WM_INITMENUPOPUP menu=%s pos=%u sys=%u", menu(n.wparam).c_str(),
                      static_cast<u32>(n.lparam & 0xFFFF), static_cast<u32>((n.lparam >> 16) & 0xFFFF));
        break;
    case pm::WM_UNINITMENUPOPUP:
        std::snprintf(b, sizeof b, "WM_UNINITMENUPOPUP menu=%s l=%llx", menu(n.wparam).c_str(), (unsigned long long)n.lparam);
        break;
    case pm::WM_MENUSELECT:
        std::snprintf(b, sizeof b, "WM_MENUSELECT item=%u flags=%04x menu=%s", static_cast<u32>(n.wparam & 0xFFFF),
                      static_cast<u32>((n.wparam >> 16) & 0xFFFF), menu(n.lparam).c_str());
        break;
    default: std::snprintf(b, sizeof b, "msg %x", n.msg);
    }
    return b;
}

void add(std::vector<std::string>& out, const std::vector<Note>& notes) {
    for (const Note& n : notes) {
        if (n.kind == Note::Kind::TakeCapture) continue;  // no message when the owner had no capture
        out.push_back(render(n));
    }
}

std::string ret_line(const PopupMenuSequence::Outcome& o) {
    char b[64];
    std::snprintf(b, sizeof b, "ret=%llu err=%x", (unsigned long long)o.ret, o.last_error);
    return b;
}

// The probe's root menu: 0 One(101), 1 Two(102, checked), 2 separator,
// 3 Sub (201, 202), 4 Three(103, grayed), 5 Four(104).
std::vector<std::string> run_choose_stwo(u32 flags) {
    PopupMenuSequence seq({flags, kRoot, 0, false});
    std::vector<std::string> out;
    add(out, seq.begin());
    add(out, seq.select(kRoot, 101, 0, false, false));
    add(out, seq.select(kRoot, 102, 0x8, false, false));
    add(out, seq.select(kRoot, 3, 0, true, false));
    add(out, seq.open_submenu(kSub, 3));
    add(out, seq.select(kSub, 201, 0, false, false));
    add(out, seq.select(kSub, 202, 0, false, false));
    seq.choose(kSub, 1, 202);
    const auto o = seq.finish();
    add(out, o.notes);
    out.push_back(ret_line(o));
    if (o.post) out.push_back(o.post_msg == pm::WM_COMMAND ? "queued WM_COMMAND" : "queued WM_MENUCOMMAND");
    return out;
}

}  // namespace

TEST(PopupMenuSequence, OracleFilesAgreeAcrossBitness) {
    const std::string a = expected_file("menu_track_probe32.expected");
    const std::string b = expected_file("menu_track_probe64.expected");
    ASSERT_FALSE(a.empty());
    EXPECT_EQ(a.substr(a.find('\n')), b.substr(b.find('\n')));
}

TEST(PopupMenuSequence, ChoosingInASubmenuMatchesWindows) {
    const std::string e = expected_file("menu_track_probe64.expected");
    auto want = scenario(e, "retcmd submenu choose Stwo");
    EXPECT_EQ(run_choose_stwo(pm::TPM_RETURNCMD), want);
    want = scenario(e, "notify submenu choose Stwo");
    // The probe prints the dispatched WM_COMMAND after "queued".
    ASSERT_FALSE(want.empty());
    want.pop_back();
    EXPECT_EQ(run_choose_stwo(0), want);
}

TEST(PopupMenuSequence, NoNotifyDropsTheMenuNotificationsOnly) {
    const std::string e = expected_file("menu_track_probe64.expected");
    auto want = scenario(e, "nonotify submenu choose Stwo");
    ASSERT_FALSE(want.empty());
    want.pop_back();
    EXPECT_EQ(run_choose_stwo(pm::TPM_NONOTIFY), want);
}

TEST(PopupMenuSequence, CancelReturnsTrueOrZeroWithReturnCmd) {
    const std::string e = expected_file("menu_track_probe64.expected");
    for (u32 flags : {0u, pm::TPM_RETURNCMD}) {
        PopupMenuSequence seq({flags, kRoot, 0, false});
        std::vector<std::string> out;
        add(out, seq.begin());
        const auto o = seq.finish();
        add(out, o.notes);
        out.push_back(ret_line(o));
        EXPECT_FALSE(o.post);
        EXPECT_EQ(out, scenario(e, flags ? "retcmd escape" : "notify escape")) << flags;
    }
}

TEST(PopupMenuSequence, SubmenuEscapeClosesItBeforeTheRoot) {
    const std::string e = expected_file("menu_track_probe64.expected");
    PopupMenuSequence seq({pm::TPM_RETURNCMD, kRoot, 0, false});
    std::vector<std::string> out;
    add(out, seq.begin());
    add(out, seq.select(kRoot, 101, 0, false, false));
    add(out, seq.select(kRoot, 102, 0x8, false, false));
    add(out, seq.select(kRoot, 3, 0, true, false));
    add(out, seq.open_submenu(kSub, 3));
    add(out, seq.select(kSub, 201, 0, false, false));
    add(out, seq.close_submenu(kSub));
    add(out, seq.select(kRoot, 3, 0, true, false));
    const auto o = seq.finish();
    add(out, o.notes);
    out.push_back(ret_line(o));
    EXPECT_EQ(out, scenario(e, "retcmd submenu escape escape"));
}

TEST(PopupMenuSequence, NotifyByPosition) {
    // bypos(root) notify submenu choose Btwo: WM_MENUCOMMAND(1, the submenu);
    // with TPM_RETURNCMD the position is returned.
    PopupMenuSequence seq({0, kRoot, pm::MNS_NOTIFYBYPOS, false});
    (void)seq.begin();
    (void)seq.open_submenu(kSub, 3);
    seq.choose(kSub, 1, 212);
    auto o = seq.finish();
    EXPECT_EQ(o.ret, 1u);
    EXPECT_TRUE(o.post);
    EXPECT_EQ(o.post_msg, pm::WM_MENUCOMMAND);
    EXPECT_EQ(o.post_w, 1u);
    EXPECT_EQ(o.post_l, kSub);
    PopupMenuSequence rc({pm::TPM_RETURNCMD, kRoot, pm::MNS_NOTIFYBYPOS, false});
    (void)rc.begin();
    rc.choose(kRoot, 1, 112);
    o = rc.finish();
    EXPECT_EQ(o.ret, 1u);  // "bypos(root) retcmd choose Two ... ret=1"
    EXPECT_FALSE(o.post);
}

TEST(PopupMenuSequence, CommandIdIsTheLowWord) {
    // window menu notify mnemonic n: WM_COMMAND w=f020 l=0.
    PopupMenuSequence seq({0, kRoot, 0, false});
    (void)seq.begin();
    seq.choose(kRoot, 3, 0xF020);
    const auto o = seq.finish();
    EXPECT_EQ(o.post_msg, pm::WM_COMMAND);
    EXPECT_EQ(o.post_w, 0xF020u);
    EXPECT_EQ(o.post_l, 0u);
}

TEST(PopupMenuSequence, MenuSelectFlags) {
    // mnemonic t: flags=8088 (MF_MOUSESELECT|MF_HILITE|MF_CHECKED); grayed
    // Three: 0081; owner-drawn: 0180; a submenu item: its position, 0090.
    PopupMenuSequence seq({0, kRoot, 0, false});
    EXPECT_EQ(render(seq.select(kRoot, 102, 0x8, false, true)[0]), "WM_MENUSELECT item=102 flags=8088 menu=root");
    EXPECT_EQ(render(seq.select(kRoot, 103, 0x3, false, false)[0]), "WM_MENUSELECT item=103 flags=0083 menu=root");
    EXPECT_EQ(render(seq.select(kRoot, 301, 0x100, false, false)[0]), "WM_MENUSELECT item=301 flags=0180 menu=root");
    EXPECT_EQ(render(seq.select(kRoot, 3, 0, true, false)[0]), "WM_MENUSELECT item=3 flags=0090 menu=root");
}

TEST(PopupMenuSequence, EmptyAndCreateMenuMenus) {
    // empty popup: capture released, WM_EXITMENULOOP, WM_UNINITMENUPOPUP;
    // ret 0, ERROR_FILE_NOT_FOUND. A CreateMenu menu: last error 2 too.
    PopupMenuSequence seq({0, kRoot, 0, false});
    std::vector<std::string> out;
    add(out, seq.begin());
    const auto o = seq.empty();
    add(out, o.notes);
    EXPECT_EQ(out, (std::vector<std::string>{"WM_ENTERMENULOOP w=1", "WM_INITMENU menu=root",
                                             "WM_INITMENUPOPUP menu=root pos=0 sys=0", "WM_CAPTURECHANGED",
                                             "WM_EXITMENULOOP w=1", "WM_UNINITMENUPOPUP menu=root l=0"}));
    EXPECT_EQ(o.ret, 0u);
    EXPECT_EQ(o.last_error, 2u);
    PopupMenuSequence bar({pm::TPM_RETURNCMD, kRoot, 0, true});
    (void)bar.begin();
    EXPECT_EQ(bar.finish().last_error, 2u);
}

TEST(PopupMenuSequence, Modeless) {
    // modeless: returns after WM_INITMENUPOPUP with the capture released
    // (TRUE, 0 with TPM_RETURNCMD); the end sends no WM_CAPTURECHANGED and a
    // TPM_RETURNCMD choice posts nothing.
    PopupMenuSequence seq({0, kRoot, pm::MNS_MODELESS, false});
    (void)seq.begin();
    auto r = seq.modeless_return();
    EXPECT_EQ(r.ret, 1u);
    seq.choose(kRoot, 1, 702);
    auto o = seq.finish();
    for (const Note& n : o.notes) EXPECT_NE(n.kind, Note::Kind::ReleaseCapture);
    EXPECT_TRUE(o.post);
    PopupMenuSequence rc({pm::TPM_RETURNCMD, kRoot, pm::MNS_MODELESS, false});
    EXPECT_EQ(rc.modeless_return().ret, 0u);
}

// ---------------------------------------------------------------------------
// Placement (menu_track_probe "rect ..."): the menu window measured 161x125.
// ---------------------------------------------------------------------------

TEST(PopupMenuPlace, AlignmentExcludeAndScreenEdges) {
    using windowing::popup_menu_place;
    const windowing::PopupMenuBounds screen{0, 0, 1920, 1080};
    const auto r = [&](i32 x, i32 y, u32 f, const windowing::PopupMenuBounds* ex = nullptr) {
        const auto p = popup_menu_place(x, y, 161, 125, f, ex, screen);
        return std::array<i32, 4>{p.left, p.top, p.right, p.bottom};
    };
    EXPECT_EQ(r(300, 300, 0x0), (std::array<i32, 4>{300, 300, 461, 425}));
    EXPECT_EQ(r(300, 300, 0x14), (std::array<i32, 4>{220, 238, 381, 363}));
    EXPECT_EQ(r(300, 300, 0x28), (std::array<i32, 4>{139, 175, 300, 300}));
    EXPECT_EQ(r(300, 300, 0x8000), (std::array<i32, 4>{300, 300, 461, 425}));
    EXPECT_EQ(r(1915, 1075, 0x0), (std::array<i32, 4>{1759, 950, 1920, 1075}));
    const windowing::PopupMenuBounds ex{250, 250, 350, 350};
    EXPECT_EQ(r(300, 300, 0x0, &ex), (std::array<i32, 4>{350, 300, 511, 425}));
    EXPECT_EQ(r(300, 300, 0x40, &ex), (std::array<i32, 4>{300, 350, 461, 475}));
}

// ---------------------------------------------------------------------------
// Parameter failures (menu_track_probe "errors").
// ---------------------------------------------------------------------------

namespace {
class TrackPopupMenuTest : public User32ExtThunkTest {
protected:
    u64 call(const std::string& name, u64 a0, u64 a1, u64 a2, u64 a3, std::vector<u64> stack) {
        cpu_.mode = cpu::CpuMode::Long;
        cpu_.gpr.rcx = a0;
        cpu_.gpr.rdx = a1;
        cpu_.gpr.r8 = a2;
        cpu_.gpr.r9 = a3;
        for (usize i = 0; i < stack.size(); ++i) (void)memory_.write_u64(cpu_.gpr.rsp + 0x28 + 8 * i, stack[i]);
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        find_export(name).handler(m);
        return cpu_.gpr.rax;
    }
    u64 call0(const std::string& name) { return call(name, 0, 0, 0, 0, {}); }
    HWND make_window(u32 owner_thread) {
        WindowData data{};
        data.parent = HWND_DESKTOP;
        data.style = WS::OVERLAPPEDWINDOW;
        data.rect = {0, 0, 200, 200};
        data.client_rect = {0, 0, 184, 161};
        data.wndproc = 0x401000;
        data.owner_thread_id = owner_thread;
        return hwnd_mgr_.create(data);
    }
};
}  // namespace

TEST_F(TrackPopupMenuTest, RefusesWhatWindowsRefuses) {
    const HWND h = make_window(ThreadManager::get_current_thread_id_static());
    const HWND other = make_window(ThreadManager::get_current_thread_id_static() + 77);
    const u64 menu = call0("CreatePopupMenu");
    ASSERT_NE(menu, 0u);
    const auto tpm = [&](u64 hmenu, u32 flags, u64 hwnd) {
        set_last_error(0xDEAD);
        return call("TrackPopupMenu", hmenu, flags, 200, 200, {0, hwnd, 0});
    };
    EXPECT_EQ(find_export("TrackPopupMenu").stdcall_bytes, 28u);
    EXPECT_EQ(find_export("TrackPopupMenuEx").stdcall_bytes, 24u);
    EXPECT_EQ(tpm(0, 0, h), 0u);              // hmenu NULL ret=0 err=579
    EXPECT_EQ(get_last_error(), 0x579u);
    EXPECT_EQ(tpm(0x123456, 0, h), 0u);       // hmenu bogus
    EXPECT_EQ(get_last_error(), 0x579u);
    EXPECT_EQ(tpm(0, 0, 0), 0u);              // hmenu NULL hwnd NULL: the menu first
    EXPECT_EQ(get_last_error(), 0x579u);
    EXPECT_EQ(tpm(menu, 0, 0), 0u);           // hwnd NULL ret=0 err=578
    EXPECT_EQ(get_last_error(), 0x578u);
    EXPECT_EQ(tpm(menu, 0, 0x123456), 0u);    // hwnd bogus
    EXPECT_EQ(get_last_error(), 0x578u);
    EXPECT_EQ(tpm(menu, 0x20100, h), 0u);     // unknown flag 0x20000: err=3ec
    EXPECT_EQ(get_last_error(), 0x3ECu);
    EXPECT_EQ(tpm(menu, 0x300, h), 0u);       // undefined flag 0x200: err=3ec
    EXPECT_EQ(get_last_error(), 0x3ECu);
    EXPECT_EQ(tpm(menu, 0, other), 0u);       // hwnd of another thread: err=57
    EXPECT_EQ(get_last_error(), 0x57u);
    constexpr GuestAddr params = BUF_ADDR + 0x100;
    for (u32 cb : {0u, 24u}) {                // TrackPopupMenuEx cbSize=0 / big: err=57
        (void)memory_.write_u32(params, cb);
        set_last_error(0xDEAD);
        EXPECT_EQ(call("TrackPopupMenuEx", menu, 0x100, 200, 200, {h, params}), 0u);
        EXPECT_EQ(get_last_error(), 0x57u);
    }
}

TEST_F(TrackPopupMenuTest, EndMenuWithNoMenuKeepsTheLastError) {
    set_last_error(0xDEAD);
    EXPECT_EQ(call0("EndMenu"), 1u);  // EndMenu no menu ret=1 err=dead
    EXPECT_EQ(get_last_error(), 0xDEADu);
}
