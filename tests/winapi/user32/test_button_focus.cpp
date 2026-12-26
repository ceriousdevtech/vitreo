/// @file test_button_focus.cpp
/// @brief The Button class procedure's focus and mouse messages
/// (WM_SETFOCUS / WM_KILLFOCUS, WM_LBUTTONDOWN / WM_LBUTTONDBLCLK /
/// WM_MOUSEMOVE / WM_LBUTTONUP / WM_CAPTURECHANGED), BM_CLICK, and BM_SETCHECK
/// on radio buttons, replayed from the winoracle rows in
/// tests/oracle_data/radio_focus_probe{32,64}.expected
/// (tools/oracle_probe/radio_focus_probe.c, Windows 11, x86 = x64).

#include <gtest/gtest.h>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>
#include <vitreo/common.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/user32/messages/message_send.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

constexpr u32 kWmSetFocus = 0x0007, kWmKillFocus = 0x0008, kWmMouseMove = 0x0200,
              kWmLButtonDown = 0x0201, kWmLButtonUp = 0x0202, kWmLButtonDblClk = 0x0203,
              kWmCaptureChanged = 0x0215, kBmGetCheck = 0x00F0, kBmSetCheck = 0x00F1,
              kBmGetState = 0x00F2, kBmClick = 0x00F5;
constexpr u32 kBsPush = 0x0, kBsCheckBox = 0x2, kBsAutoCheckBox = 0x3, kBsRadio = 0x4,
              kBsAutoRadio = 0x9, kBsOwnerDraw = 0xB, kBsNotify = 0x4000, kWsGroup = 0x00020000,
              kWsTabStop = 0x00010000, kMkLButton = 0x0001;

constexpr u64 point(i32 x, i32 y) {
    return (static_cast<u64>(static_cast<u16>(y)) << 16) | static_cast<u16>(x);
}

struct Side { u32 chk = 0, st = 0, ts = 0; };
struct State { Side a, b; };
struct Case {
    std::string type, method;
    int checked = 0, notify = 0;
    std::vector<std::pair<u32, u32>> commands;  // (id, code) in order
    std::map<std::string, State> states;       // "before", "down", "after", ...
};

u32 type_style(const std::string& t) {
    if (t == "push") return kBsPush;
    if (t == "checkbox") return kBsCheckBox;
    if (t == "autocheckbox") return kBsAutoCheckBox;
    if (t == "ownerdraw") return kBsOwnerDraw;
    if (t == "radio") return kBsRadio;
    return kBsAutoRadio;
}

std::vector<Case> read_cases(const char* file) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
    std::vector<Case> cases;
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("case ", 0) == 0) {
            Case c;
            char type[32] = {}, method[64] = {};
            if (std::sscanf(line.c_str(), "case type=%31s checked=%d notify=%d method=%63s", type,
                            &c.checked, &c.notify, method) == 4) {
                c.type = type; c.method = method;
                cases.push_back(c);
            }
            continue;
        }
        if (cases.empty()) continue;
        Case& c = cases.back();
        unsigned id = 0, code = 0;
        if (std::sscanf(line.c_str(), "  parent COMMAND id=%u code=%u", &id, &code) == 2) {
            c.commands.emplace_back(id, code);
            continue;
        }
        char tag[32] = {};
        const auto at = line.find("A:chk=");
        if (at != std::string::npos && std::sscanf(line.c_str(), "  state %31s", tag) == 1) {
            State s;
            if (std::sscanf(line.c_str() + at, "A:chk=%u,st=%x,ts=%u B:chk=%u,st=%x,ts=%u",
                            &s.a.chk, &s.a.st, &s.a.ts, &s.b.chk, &s.b.st, &s.b.ts) == 6) {
                c.states[tag] = s;
            }
        }
    }
    return cases;
}

class ButtonFocusTest : public ::testing::Test {
protected:
    HwndManager hwnd_mgr;
    MessageQueue queue;
    CocoaBridge bridge;
};

}  // namespace

TEST_F(ButtonFocusTest, FocusMouseClickAndSetCheckMatchWindows) {
    for (const char* file : {"radio_focus_probe32.expected", "radio_focus_probe64.expected"}) {
        SCOPED_TRACE(file);
        const std::vector<Case> cases = read_cases(file);
        ASSERT_EQ(cases.size(), 180u);
        for (const Case& c : cases) {
            SCOPED_TRACE(c.type + " checked=" + std::to_string(c.checked) +
                         " notify=" + std::to_string(c.notify) + " " + c.method);
            ASSERT_EQ(c.states.count("after"), 1u);
            WindowData pd;
            pd.title = L"rfp";
            pd.wndproc = 0x401000;
            pd.parent = HWND_DESKTOP;
            const HWND parent = hwnd_mgr.create(pd);
            const auto button = [&](u32 style, u32 id) {
                WindowData b;
                b.class_name = L"Button";
                b.parent = parent;
                b.style = WS::CHILD | WS::VISIBLE | style;
                b.ctrl_id = id;
                b.client_rect = Rect{0, 0, 200, 20};  // the probe's 200 x 20 buttons
                return hwnd_mgr.create(b);
            };
            const u32 type = type_style(c.type);
            const u32 notify = c.notify ? kBsNotify : 0;
            const HWND anchor = button(kBsPush | kWsGroup | kWsTabStop, 1);
            const HWND a = button(type | notify | kWsGroup | kWsTabStop, 10);
            const HWND b = button((type == kBsPush || type == kBsOwnerDraw ? kBsRadio : type) | notify, 11);
            (void)button(kBsPush | kWsGroup | kWsTabStop, 12);

            MessageSendManager msm(hwnd_mgr, queue, bridge);
            std::vector<std::pair<u32, u32>> commands;
            bool logging = false;
            msm.set_wndproc_callback([&](HWND h, u32 m, u64 wp, u64 lp, u64) -> u64 {
                if (logging && h == parent && m == WM::COMMAND && static_cast<HWND>(lp) != 0) {
                    commands.emplace_back(static_cast<u32>(wp & 0xFFFF), static_cast<u32>((wp >> 16) & 0xFFFF));
                }
                return 0;
            });
            // SetFocus: WM_KILLFOCUS to the old focus, WM_SETFOCUS to the new.
            HWND focus = NULL_HWND;
            const auto set_focus = [&](HWND h) {
                const HWND prev = focus;
                if (prev == h) return;
                focus = h;
                if (prev != NULL_HWND) (void)msm.send_message(prev, kWmKillFocus, h, 0);
                (void)msm.send_message(h, kWmSetFocus, prev, 0);
            };
            msm.set_focus_hook(set_focus);
            (void)msm.send_message(a, kBmSetCheck, c.checked ? 1 : 0, 0);
            (void)msm.send_message(b, kBmSetCheck, c.checked ? 0 : 1, 0);
            set_focus(anchor);

            const auto tabstop = [&](HWND h) {
                return (hwnd_mgr.find(h)->style & kWsTabStop) != 0 ? 1u : 0u;
            };
            const auto expect_state = [&](const char* tag) {
                const auto it = c.states.find(tag);
                ASSERT_NE(it, c.states.end()) << tag;
                SCOPED_TRACE(tag);
                const State& s = it->second;
                EXPECT_EQ(msm.send_message(a, kBmGetCheck, 0, 0), s.a.chk);
                EXPECT_EQ(msm.send_message(a, kBmGetState, 0, 0), s.a.st);
                EXPECT_EQ(tabstop(a), s.a.ts);
                EXPECT_EQ(msm.send_message(b, kBmGetCheck, 0, 0), s.b.chk);
                EXPECT_EQ(msm.send_message(b, kBmGetState, 0, 0), s.b.st);
                EXPECT_EQ(tabstop(b), s.b.ts);
            };
            expect_state("before");

            logging = true;
            const std::string& m = c.method;
            const u64 in = point(5, 5), out = point(-5, -5);
            if (m == "send_wm_setfocus" || m == "send_wm_setfocus_capture_self") {
                (void)msm.send_message(a, kWmSetFocus, anchor, 0);
            } else if (m == "setfocus" || m == "setfocus_capture_self" || m == "setfocus_capture_other") {
                set_focus(a);
            } else if (m == "setfocus_then_anchor") {
                set_focus(a);
                expect_state("focused");
                set_focus(anchor);
            } else if (m == "bm_setcheck") {
                (void)msm.send_message(a, kBmSetCheck, 1, 0);
            } else if (m == "bm_setcheck_indeterminate") {
                (void)msm.send_message(a, kBmSetCheck, 2, 0);
            } else if (m == "bm_click") {
                (void)msm.send_message(a, kBmClick, 0, 0);
            } else if (m == "lbuttondown_up" || m == "lbuttondown_up_outside") {
                (void)msm.send_message(a, kWmLButtonDown, kMkLButton, in);
                expect_state("down");
                (void)msm.send_message(a, kWmLButtonUp, 0, m == "lbuttondown_up" ? in : out);
            } else if (m == "lbuttondown_move_outside_up") {
                (void)msm.send_message(a, kWmLButtonDown, kMkLButton, in);
                (void)msm.send_message(a, kWmMouseMove, kMkLButton, out);
                expect_state("moved");
                (void)msm.send_message(a, kWmLButtonUp, 0, out);
            } else if (m == "lbuttondown_capture_lost_up") {
                // SetCapture(parent): the button's WM_CAPTURECHANGED names it.
                (void)msm.send_message(a, kWmLButtonDown, kMkLButton, in);
                (void)msm.send_message(a, kWmCaptureChanged, 0, parent);
                expect_state("lost");
                (void)msm.send_message(a, kWmLButtonUp, 0, in);
            } else if (m == "lbuttondown_focus_lost_up") {
                (void)msm.send_message(a, kWmLButtonDown, kMkLButton, in);
                set_focus(anchor);
                expect_state("lost");
                (void)msm.send_message(a, kWmLButtonUp, 0, in);
            } else if (m == "lbutton_dblclk") {
                (void)msm.send_message(a, kWmLButtonDown, kMkLButton, in);
                (void)msm.send_message(a, kWmLButtonUp, 0, in);
                expect_state("first");
                (void)msm.send_message(a, kWmLButtonDblClk, kMkLButton, in);
                expect_state("dblclk");
                (void)msm.send_message(a, kWmLButtonUp, 0, in);
            } else {
                ADD_FAILURE() << "unknown method";
            }
            logging = false;
            EXPECT_EQ(commands, c.commands);
            expect_state("after");
        }
    }
}
