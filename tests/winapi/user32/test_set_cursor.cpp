/// @file test_set_cursor.cpp
/// @brief WM_SETCURSOR replayed against Windows: DefWindowProc's cursor for
/// each hit code, and the WM_NCHITTEST / WM_SETCURSOR / WM_NC* routing of
/// uncaptured mouse input.
///
/// tests/oracle_data/setcursor_probe{32,64}.expected
/// (tools/oracle_probe/setcursor_probe.c). The "dwp", "parent", "owner",
/// "owned-popup" and "captured" rows call DefWindowProc(WM_SETCURSOR) directly
/// and record the result and GetCursor(); the "input" blocks record what real
/// input sent and what GetMessage returned.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <vitreo/common.hpp>
#include <capsule/vfs/vfs.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <windowing/model/window_types.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/user32/classes/window_class.hpp>
#include <winapi/user32/messages/message_loop.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/user32/messages/mouse_hit_routing.hpp>
#include <winapi/user32/user32_ext.hpp>
#include <winapi/user32/windows/def_window_proc.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

std::vector<std::string> oracle_lines(const char* file) {
    std::ifstream in(std::string(VITREO_SOURCE_DIR) + "/tests/oracle_data/" + file);
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) lines.push_back(line);
    return lines;
}

// Handles standing in for LoadCursor(NULL, IDC_*), the sentinel cursor the
// probe sets first, and the IDC_* names the probe prints.
constexpr u32 kSystemBase = 0x10000;
constexpr u32 kSentinel = 0xDEAD;
const std::map<u32, std::string> kIdcNames = {
    {32512, "ARROW"}, {32513, "IBEAM"}, {32514, "WAIT"}, {32515, "CROSS"},
    {32516, "UPARROW"}, {32642, "SIZENWSE"}, {32643, "SIZENESW"}, {32644, "SIZEWE"},
    {32645, "SIZENS"}, {32646, "SIZEALL"}, {32648, "NO"}, {32649, "HAND"},
    {32650, "APPSTARTING"}, {32651, "HELP"},
};

std::string cursor_name(u32 cursor) {
    if (cursor == 0) return "null";
    if (cursor == kSentinel) return "sentinel";
    const auto it = kIdcNames.find(cursor - kSystemBase);
    return it != kIdcNames.end() ? it->second : "other";
}

u64 setcursor_lparam(i32 hit, u32 mouse) {
    return (u64{mouse & 0xFFFFu} << 16) | static_cast<u16>(hit);
}

/// The probe's windows: a top-level window of class cursor IBEAM, a child of
/// class cursor HAND, an owned popup of the child's class and a top-level
/// window whose class has no cursor.
class SetCursorOracle : public ::testing::Test {
protected:
    void SetUp() override {
        dwp.set_message_send_manager(&sender);
        dwp.set_wclass_manager(&classes);
        dwp.set_apply_cursor([this](u32 c) { current = c; });
        dwp.set_system_cursor([](u32 idc) { return kSystemBase + idc; });
        top = make(class_with(32513, L"Top"), WS::OVERLAPPEDWINDOW, HWND_DESKTOP);
        child = make(class_with(32649, L"Child"), WS::CHILD, top);
        popup = make(class_with(32649, L"Popup"), WS::POPUP, top);
        none = make(class_with(0, L"None"), WS::OVERLAPPEDWINDOW, HWND_DESKTOP);
        sender.set_wndproc_callback([this](HWND target, u32 msg, u64 w, u64 l, u64) -> u64 {
            if (target != top || msg != WM::SETCURSOR) return 0;
            char buf[96];
            std::snprintf(buf, sizeof(buf), "w=%s hit=%d msg=0x%04x", who(static_cast<HWND>(w)),
                          static_cast<i16>(l & 0xFFFFu), static_cast<unsigned>((l >> 16) & 0xFFFFu));
            seen = buf;
            return parent_answer;
        });
    }

    u16 class_with(u32 idc, const wchar_t* name) {
        WindowClassData cls;
        cls.class_name = std::wstring(L"VitreoSetCursor") + name;
        cls.hcursor = idc != 0 ? kSystemBase + idc : 0;
        return classes.register_class(cls);
    }

    HWND make(u16 atom, u32 style, HWND parent) {
        WindowData data;
        data.class_atom = atom;
        data.style = style;
        data.parent = parent;
        data.wndproc = 0x401000;
        return hwnd_mgr.create(data);
    }

    const char* who(HWND h) const {
        return h == top ? "top" : h == child ? "child" : h == NULL_HWND ? "null" : "other";
    }

    /// DefWindowProc(@p hwnd, WM_SETCURSOR, @p wparam, ...) after SetCursor(sentinel).
    u64 call(HWND hwnd, u64 wparam, i32 hit, u32 mouse, u64 answer) {
        current = kSentinel;
        seen.clear();
        parent_answer = answer;
        return dwp.def_window_proc(hwnd, WM::SETCURSOR, wparam, setcursor_lparam(hit, mouse));
    }

    std::string outcome(u64 result) const {
        return std::to_string(result) + " cursor=" + cursor_name(current);
    }

    HwndManager hwnd_mgr;
    MessageQueue queue;
    GuestMemory memory;
    CocoaBridge bridge;
    MessageSendManager sender{hwnd_mgr, queue, bridge};
    WindowClassManager classes;
    DefWindowProcManager dwp{hwnd_mgr, queue, memory};
    HWND top = 0, child = 0, popup = 0, none = 0;
    u32 current = kSentinel;
    u64 parent_answer = 0;
    std::string seen;

    void replay_default_rows(const char* file);
};

void SetCursorOracle::replay_default_rows(const char* file) {
    int rows = 0;
    for (const std::string& line : oracle_lines(file)) {
        char label[32] = {}, cursor[32] = {}, saw[96] = {};
        unsigned mouse = 0;
        int hit = 0, result = 0, answer = 0;
        std::string got, want;
        if (std::sscanf(line.c_str(), "dwp class=%31s msg=0x%x hit=%d -> %d cursor=%31s", label,
                        &mouse, &hit, &result, cursor) == 5) {
            const HWND hwnd = std::strcmp(label, "IBEAM") == 0 ? top : none;
            got = outcome(call(hwnd, hwnd, hit, mouse, 0));
            want = std::to_string(result) + " cursor=" + cursor;
        } else if (std::sscanf(line.c_str(),
                               "parent answer=%d hit=%d -> %d cursor=%31s parent_saw=[%95[^]]",
                               &answer, &hit, &result, cursor, saw) >= 4 &&
                   line.find(" msg=0 ") == std::string::npos) {
            got = outcome(call(child, child, hit, 0x0200, static_cast<u64>(answer))) +
                  " saw=" + seen;
            want = std::to_string(result) + " cursor=" + cursor + " saw=" + saw;
        } else if (std::sscanf(line.c_str(),
                               "parent answer=%d hit=%d msg=0 -> %d cursor=%31s parent_saw=[%95[^]]",
                               &answer, &hit, &result, cursor, saw) == 5) {
            got = outcome(call(child, child, hit, 0, static_cast<u64>(answer))) + " saw=" + seen;
            want = std::to_string(result) + " cursor=" + cursor + " saw=" + saw;
        } else if (std::sscanf(line.c_str(),
                               "parent wparam=top hit=%d -> %d cursor=%31s parent_saw=[%95[^]]",
                               &hit, &result, cursor, saw) == 4) {
            got = outcome(call(child, top, hit, 0x0200, 0)) + " saw=" + seen;
            want = std::to_string(result) + " cursor=" + cursor + " saw=" + saw;
        } else if (line.rfind("owner dwp=", 0) == 0) {
            char dwp_on[16] = {}, wparam[16] = {};
            ASSERT_GE(std::sscanf(line.c_str(),
                                  "owner dwp=%15s wparam=%15s hit=%d -> %d cursor=%31s "
                                  "parent_saw=[%95[^]]",
                                  dwp_on, wparam, &hit, &result, cursor, saw), 5)
                << line;
            const HWND hwnd = std::strcmp(dwp_on, "top") == 0 ? top : child;
            const u64 w = std::strcmp(wparam, "child") == 0 ? child : 0;
            got = outcome(call(hwnd, w, hit, 0x0200, 0)) + " saw=" + seen;
            want = std::to_string(result) + " cursor=" + cursor + " saw=" + saw;
        } else if (std::sscanf(line.c_str(),
                               "owned-popup owner_answer=%d hit=%d -> %d cursor=%31s", &answer,
                               &hit, &result, cursor) == 4) {
            got = outcome(call(popup, popup, hit, 0x0200, static_cast<u64>(answer))) +
                  " saw=" + seen;
            want = std::to_string(result) + " cursor=" + cursor + " saw=";
        } else if (std::sscanf(line.c_str(), "captured hit=%d -> %d cursor=%31s", &hit, &result,
                               cursor) == 3) {
            // DefWindowProc does not look at the capture.
            got = outcome(call(top, top, hit, 0x0200, 0));
            want = std::to_string(result) + " cursor=" + cursor;
        } else {
            continue;
        }
        ++rows;
        EXPECT_EQ(got, want) << line;
    }
    EXPECT_EQ(rows, 2 * 6 * 28 + 12 + 1 + 3 + 2 + 1 + 1) << file;
}

/// One mouse message of an "input" block: the hit code and client message
/// WM_SETCURSOR carried (none while captured), and what GetMessage returned.
struct InputStep {
    std::string where;
    bool captured = false;
    std::string window;        ///< "top" or "child"
    i32 hit = 0;
    u32 mouse = 0;
    i32 x = 0, y = 0;          ///< the input point, window-relative to top
    bool delivered = false;
    u32 message = 0;
    i32 nc_hit = 0;
    i32 nc_x = 0, nc_y = 0;
};

std::vector<InputStep> input_steps(const char* file) {
    std::vector<InputStep> steps;
    InputStep base;
    bool pending = false;
    for (const std::string& line : oracle_lines(file)) {
        char name[48] = {}, who[16] = {}, w[16] = {};
        int x = 0, y = 0, hit = 0;
        unsigned mouse = 0, wp = 0;
        if (std::sscanf(line.c_str(), "input %47s at top-rel=(%d,%d)", name, &x, &y) == 3) {
            pending = false;
            base = InputStep{};
            base.where = name;
            base.captured = line.find(" captured") != std::string::npos;
            base.x = x;
            base.y = y;
        } else if (std::sscanf(line.c_str(), "  recv %15s WM_SETCURSOR w=%15s hit=%d msg=0x%x",
                               who, w, &hit, &mouse) == 4) {
            // The parent's copy (DefWindowProc forwarding a child's) is not input.
            if (std::strcmp(who, w) != 0) continue;
            steps.push_back(base);
            steps.back().window = who;
            steps.back().hit = hit;
            steps.back().mouse = mouse;
            pending = true;
        } else if (std::sscanf(line.c_str(), "  get %15s nc msg=0x%x hit=%d top-rel=(%d,%d)", who,
                               &mouse, &hit, &x, &y) == 5) {
            EXPECT_TRUE(pending) << line;
            if (!pending) continue;
            steps.back().delivered = true;
            steps.back().message = mouse;
            steps.back().nc_hit = hit;
            steps.back().nc_x = x;
            steps.back().nc_y = y;
            pending = false;
        } else if (std::sscanf(line.c_str(), "  get %15s msg=0x%x w=0x%x client=(%d,%d)", who,
                               &mouse, &wp, &x, &y) == 5) {
            if (!pending) {
                steps.push_back(base);
                steps.back().window = who;
                steps.back().mouse = mouse;
            }
            steps.back().delivered = true;
            steps.back().message = mouse;
            pending = false;
        }
    }
    return steps;
}

void replay_input(const char* file) {
    using mouse_hit_routing::Routed;
    constexpr HWND kTop = 0x100, kChild = 0x200;
    const std::vector<InputStep> steps = input_steps(file);
    ASSERT_EQ(steps.size(), 34u) << file;
    for (const InputStep& s : steps) {
        SCOPED_TRACE(s.where + " msg=" + std::to_string(s.mouse));
        const HWND hwnd = s.window == "child" ? kChild : kTop;
        MSG msg{};
        msg.hwnd = hwnd;
        msg.message = s.mouse;
        msg.lParam = 0x00100020u;
        msg.cursor_hwnd = s.captured ? NULL_HWND : hwnd;
        std::vector<std::string> sent;
        const Routed routed = mouse_hit_routing::route(
            msg, Point{s.x, s.y}, true, [&](HWND to, u32 message, u64 wparam, u64 lparam) -> u64 {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "0x%x 0x%04x 0x%llx 0x%llx", to, message,
                              static_cast<unsigned long long>(wparam),
                              static_cast<unsigned long long>(lparam));
                sent.emplace_back(buf);
                return static_cast<u64>(static_cast<i64>(s.hit));
            });
        if (s.captured) {
            EXPECT_EQ(routed, Routed::Unrouted);
            EXPECT_TRUE(sent.empty());
            EXPECT_EQ(msg.message, s.message);
            continue;
        }
        char hittest[96], setcursor[96];
        std::snprintf(hittest, sizeof(hittest), "0x%x 0x0084 0x0 0x%x", hwnd,
                      (static_cast<u32>(static_cast<u16>(s.y)) << 16) | static_cast<u16>(s.x));
        std::snprintf(setcursor, sizeof(setcursor), "0x%x 0x0020 0x%x 0x%llx", hwnd, hwnd,
                      static_cast<unsigned long long>(setcursor_lparam(s.hit, s.mouse)));
        EXPECT_EQ(sent, (std::vector<std::string>{hittest, setcursor}));
        EXPECT_EQ(msg.cursor_hwnd, NULL_HWND);
        if (!s.delivered) {
            EXPECT_EQ(routed, Routed::Dropped);
        } else if (s.message == s.mouse) {
            EXPECT_EQ(routed, Routed::Client);
            EXPECT_EQ(msg.lParam, 0x00100020u);
        } else {
            EXPECT_EQ(routed, Routed::NonClient);
            EXPECT_EQ(msg.message, s.message);
            EXPECT_EQ(static_cast<i32>(msg.wParam), s.nc_hit);
            EXPECT_EQ(static_cast<i16>(msg.lParam & 0xFFFFu), s.nc_x);
            EXPECT_EQ(static_cast<i16>(msg.lParam >> 16), s.nc_y);
            EXPECT_EQ(msg.pt.x, s.nc_x);
            EXPECT_EQ(msg.pt.y, s.nc_y);
        }
    }
}

} // namespace

TEST_F(SetCursorOracle, DefWindowProcMatchesWindowsX64) {
    replay_default_rows("setcursor_probe64.expected");
}

TEST_F(SetCursorOracle, DefWindowProcMatchesWindowsX86) {
    replay_default_rows("setcursor_probe32.expected");
}

TEST(MouseHitRouting, MatchesWindowsInputX64) { replay_input("setcursor_probe64.expected"); }

TEST(MouseHitRouting, MatchesWindowsInputX86) { replay_input("setcursor_probe32.expected"); }

// Learn WM_NCMOUSEMOVE .. WM_NCXBUTTONDBLCLK; the wheels have no WM_NC* form
// and are never hit-tested.
TEST(MouseHitRouting, NonClientFormsOfEveryMouseMessage) {
    using mouse_hit_routing::nonclient_message;
    const std::pair<u32, u32> forms[] = {
        {0x0200, 0x00A0}, {0x0201, 0x00A1}, {0x0202, 0x00A2}, {0x0203, 0x00A3},
        {0x0204, 0x00A4}, {0x0205, 0x00A5}, {0x0206, 0x00A6}, {0x0207, 0x00A7},
        {0x0208, 0x00A8}, {0x0209, 0x00A9}, {0x020B, 0x00AB}, {0x020C, 0x00AC},
        {0x020D, 0x00AD},
    };
    for (const auto& [client, nonclient] : forms) EXPECT_EQ(nonclient_message(client), nonclient);
    EXPECT_EQ(nonclient_message(0x020A), 0u);
    EXPECT_EQ(nonclient_message(0x020E), 0u);
    MSG wheel{};
    wheel.hwnd = 0x100;
    wheel.message = 0x020A;
    wheel.cursor_hwnd = 0x100;
    bool sent = false;
    EXPECT_EQ(mouse_hit_routing::route(wheel, Point{1, 2}, true,
                                       [&](HWND, u32, u64, u64) -> u64 { sent = true; return 2; }),
              mouse_hit_routing::Routed::Unrouted);
    EXPECT_FALSE(sent);
}

// A PM_NOREMOVE peek hit-tests (so it sees the WM_NC* form) but sends no
// WM_SETCURSOR; that is sent once, when the message is removed.
TEST(MouseHitRouting, PeekWithoutRemoveSendsNoSetCursor) {
    MSG msg{};
    msg.hwnd = 0x100;
    msg.message = 0x0201;
    msg.cursor_hwnd = 0x100;
    std::vector<u32> sent;
    const auto routed = mouse_hit_routing::route(msg, Point{3, 4}, false,
                                                  [&](HWND, u32 message, u64, u64) -> u64 {
                                                      sent.push_back(message);
                                                      return 10;  // HTLEFT
                                                  });
    EXPECT_EQ(routed, mouse_hit_routing::Routed::NonClient);
    EXPECT_EQ(sent, (std::vector<u32>{WM::NCHITTEST}));
    EXPECT_EQ(msg.message, 0x00A1u);
    EXPECT_EQ(msg.wParam, 10u);
}

// ncinput_probe{32,64}.expected "tr-" cases: a window answering HTTRANSPARENT
// gets no WM_SETCURSOR.
TEST(MouseHitRouting, TransparentSendsOnlyTheHitTest) {
    MSG msg{};
    msg.hwnd = 0x100;
    msg.message = 0x0201;
    msg.cursor_hwnd = 0x100;
    msg.lParam = 0x00050006u;
    std::vector<u32> sent;
    const auto routed = mouse_hit_routing::route(msg, Point{3, 4}, true,
                                                  [&](HWND, u32 message, u64, u64) -> u64 {
                                                      sent.push_back(message);
                                                      return static_cast<u64>(-1);
                                                  });
    EXPECT_EQ(routed, mouse_hit_routing::Routed::Transparent);
    EXPECT_EQ(sent, (std::vector<u32>{WM::NCHITTEST}));
    EXPECT_EQ(msg.message, 0x0201u);
    EXPECT_EQ(msg.lParam, 0x00050006u);
    EXPECT_EQ(msg.cursor_hwnd, NULL_HWND);
}

namespace {

// The probe's windows: "top" (WS_OVERLAPPEDWINDOW at 200,200 300x200, client
// at 8,31) holding children A (20,20 100x80, above) and B (60,40 100x80);
// "under" (bordered popup at 400,250 300x200) beneath it on the same thread;
// "other" (bordered popup at 100,330 200x200) on another thread.
struct ProbeWindows {
    HwndManager mgr;
    std::map<std::string, HWND> by_name;

    HWND add(const char* name, HWND parent, Rect rect, Point client_offset, u32 style, u32 tid) {
        WindowData w{};
        w.parent = parent;
        w.style = style;
        w.rect = rect;
        w.client_offset = client_offset;
        w.client_rect = {0, 0, rect.width() - 2 * client_offset.x,
                         rect.height() - client_offset.y - client_offset.x};
        w.visible = true;
        w.owner_thread_id = tid;
        return by_name[name] = mgr.create(w);
    }
    ProbeWindows() {
        constexpr u32 kChild = 0x40000000u, kPopup = 0x80000000u;
        add("other", HWND_DESKTOP, {100, 330, 300, 530}, {1, 1}, kPopup, 2);
        add("under", HWND_DESKTOP, {400, 250, 700, 450}, {1, 1}, kPopup, 1);
        const HWND top = add("top", HWND_DESKTOP, {200, 200, 500, 400}, {8, 31}, 0, 1);
        add("B", top, {60, 40, 160, 120}, {0, 0}, kChild, 1);
        const HWND a = add("A", top, {20, 20, 120, 100}, {0, 0}, kChild, 1);
        (void)mgr.set_z_order(a, 0);
        (void)mgr.set_z_order(by_name["under"], 0);
        (void)mgr.set_z_order(top, 0);
    }
};

void replay_transparent(const char* file) {
    ProbeWindows windows;
    const std::vector<std::string> lines = oracle_lines(file);
    int cases = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind("case tr-", 0) != 0) continue;
        SCOPED_TRACE(lines[i]);
        // The first input event: every WM_NCHITTEST until the first "get"
        // (or the next event's first hit test, when nothing is delivered).
        std::vector<std::string> asked;
        std::string delivered;
        int x = 0, y = 0;
        for (size_t j = i + 1; j < lines.size() && lines[j].rfind("case ", 0) != 0; ++j) {
            char who[16];
            int hx, hy;
            if (std::sscanf(lines[j].c_str(), "  recv %15s WM_NCHITTEST at=(%d,%d)", who, &hx,
                            &hy) == 3) {
                if (!asked.empty() && asked.front() == who) break;
                asked.emplace_back(who);
                x = hx;
                y = hy;
            } else if (std::sscanf(lines[j].c_str(), "  get %15s", who) == 1) {
                delivered = who;
                break;
            }
        }
        if (asked.empty()) continue;  // the classic caption hit test was not logged
        ++cases;
        const Point screen{x + 200, y + 200};
        EXPECT_EQ(windows.mgr.window_from_point(screen), windows.by_name[asked.front()]);
        std::vector<HWND> passed;
        for (size_t k = 0; k < asked.size(); ++k) {
            if (k + 1 == asked.size() && asked[k] == delivered) break;
            passed.push_back(windows.by_name[asked[k]]);
            const HWND next = windows.mgr.window_from_point_beneath(screen, passed, 1);
            if (k + 1 < asked.size()) {
                EXPECT_EQ(next, windows.by_name[asked[k + 1]]) << "after " << asked[k];
            } else {
                EXPECT_TRUE(next == NULL_HWND || next == HWND_DESKTOP) << "after " << asked[k];
            }
        }
    }
    EXPECT_GE(cases, 9) << file;
}

// Every WM_SYSCOMMAND DefWindowProc sent for a press or double-click, from
// the WM_NCLBUTTONDOWN / WM_NCLBUTTONDBLCLK just before it.
void replay_nc_commands(const char* file) {
    const std::vector<std::string> lines = oracle_lines(file);
    std::string name;
    u32 last_msg = 0;
    int last_hit = 0, checked = 0;
    for (const std::string& line : lines) {
        char who[16];
        unsigned msg = 0, command = 0;
        int hit = 0, ax, ay;
        if (line.rfind("case ", 0) == 0) {
            name = line;
            last_msg = 0;
        } else if (std::sscanf(line.c_str(), "  recv %15s nc msg=0x%x hit=%d at=(%d,%d)", who,
                               &msg, &hit, &ax, &ay) == 5) {
            if (msg == 0x00A1 || msg == 0x00A3) {
                last_msg = msg;
                last_hit = hit;
            }
        } else if (std::sscanf(line.c_str(), "  recv %15s WM_SYSCOMMAND w=0x%x", who,
                               &command) == 2) {
            SCOPED_TRACE(name);
            ASSERT_NE(last_msg, 0u);
            const bool maximized = name.find("maximized") != std::string::npos;
            const u64 ht = static_cast<u64>(last_hit);
            u64 expect = last_msg == 0x00A3 ? nc_command::double_click(ht, maximized)
                                            : nc_command::press(ht);
            if (last_msg == 0x00A1 && expect == 0) expect = nc_command::button(ht, maximized);
            EXPECT_EQ(expect, command) << "hit " << last_hit;
            ++checked;
            last_msg = 0;
        }
    }
    EXPECT_GE(checked, 30) << file;
    // No command for a double-click on a caption button.
    EXPECT_EQ(nc_command::double_click(HT::CLOSE, false), 0u);
    EXPECT_EQ(nc_command::press(HT::CLOSE), 0u);
}

void replay_nc_filters(const char* file) {
    struct RestoreThread {
        u32 previous = ThreadManager::get_current_thread_id_static();
        ~RestoreThread() { ThreadManager::set_current_thread_id(previous); }
    } restore_thread;
    ThreadManager::set_current_thread_id(1);
    GuestMemory memory;
    capsule::Vfs vfs;
    HwndManager windows;
    WindowClassManager classes;
    CocoaBridge bridge;
    MessageQueue queue;
    MessageSendManager sender{windows, queue, bridge};
    User32ExtManager extension{memory, vfs, windows, classes, bridge, queue};
    MessageLoopManager loop{windows, queue, bridge};
    extension.set_message_send_manager(&sender);
    loop.set_user32_ext_manager(&extension);

    WindowData window;
    window.parent = HWND_DESKTOP;
    window.owner_thread_id = 1;
    window.wndproc = 0x401000;
    window.visible = true;
    const HWND hwnd = windows.create(window);
    i32 hit = 0;
    std::vector<u32> calls;
    sender.set_wndproc_callback([&](HWND target, u32 message, u64, u64, u64) -> u64 {
        EXPECT_EQ(target, hwnd);
        calls.push_back(message);
        return message == WM::NCHITTEST ? static_cast<u64>(hit) : 0;
    });

    bool in_case = false, first_peek = false;
    int checked = 0;
    for (const std::string& line : oracle_lines(file)) {
        if (line.starts_with("case ")) {
            in_case = line.starts_with("case filter-");
            if (in_case) {
                first_peek = true;
                hit = line.starts_with("case filter-caption-") ? HT::CAPTION : HT::CLIENT;
                MSG input{};
                input.hwnd = hwnd;
                input.cursor_hwnd = hwnd;
                input.message = WM::MOUSEMOVE;
                input.pt = {353, hit == HT::CAPTION ? 215 : 300};
                ASSERT_TRUE(queue.post_input(input));
            }
            continue;
        }
        if (!in_case) continue;
        unsigned min = 0, max = 0, delivered = 0, wparam = 0;
        int expected = 0;
        char who[16];
        int fields = std::sscanf(line.c_str(), "  peek 0x%x..0x%x -> %d %15s msg=0x%x w=0x%x",
                                 &min, &max, &expected, who, &delivered, &wparam);
        if (fields < 3) {
            fields = std::sscanf(line.c_str(), "  peek all -> %d %15s msg=0x%x w=0x%x",
                                 &expected, who, &delivered, &wparam);
            if (fields < 1) continue;
        }
        SCOPED_TRACE(line);
        ++checked;
        calls.clear();
        const bool had_input = first_peek || !queue.empty();
        MSG msg{};
        EXPECT_EQ(loop.peek_message(msg, 0, min, max, PM::REMOVE), expected != 0);
        if (expected != 0) {
            EXPECT_EQ(msg.hwnd, hwnd);
            EXPECT_EQ(msg.message, delivered);
            EXPECT_EQ(msg.wParam, wparam);
            EXPECT_EQ(calls, (std::vector<u32>{WM::NCHITTEST, WM::SETCURSOR}));
        } else if (had_input) {
            EXPECT_EQ(calls, (std::vector<u32>{WM::NCHITTEST}));
        } else {
            EXPECT_TRUE(calls.empty());
        }
        first_peek = false;
    }
    EXPECT_EQ(checked, 10) << file;
}

void replay_scroll_tracking(const char* file, const char* scenario,
                            Point pressed, bool vertical, bool thumb) {
    std::vector<std::string> expected;
    bool tracking = false, in_case = false;
    for (const auto& line : oracle_lines(file)) {
        if (line.starts_with("scroll tracking:")) tracking = true;
        if (line.starts_with("case ")) {
            if (in_case) break;
            in_case = tracking && line.substr(5) == scenario;
        } else if (in_case &&
                   (line.starts_with("  recv scroll WM_CAPTURECHANGED ") ||
                    line.starts_with("  recv scroll WM_VSCROLL ") ||
                    line.starts_with("  recv scroll WM_HSCROLL "))) {
            expected.push_back(line.substr(0, line.find(" t=")));
        }
    }
    ASSERT_FALSE(expected.empty()) << scenario;

    const u32 previous_thread = ThreadManager::get_current_thread_id_static();
    ThreadManager::set_current_thread_id(1);
    GuestMemory memory;
    capsule::Vfs vfs;
    HwndManager windows;
    WindowClassManager classes;
    CocoaBridge bridge;
    MessageQueue queue;
    MessageSendManager sender{windows, queue, bridge};
    User32ExtManager extension{memory, vfs, windows, classes, bridge, queue};
    MessageLoopManager loop{windows, queue, bridge};
    DefWindowProcManager dwp{windows, queue, memory};
    extension.set_message_send_manager(&sender);
    extension.set_message_loop_manager(&loop);
    loop.set_user32_ext_manager(&extension);
    dwp.set_message_send_manager(&sender);
    dwp.set_track_nc_scroll([&](HWND target, bool axis, Point point) {
        extension.track_nc_scroll(target, axis, point);
    });
    dwp.set_cancel_mouse_mode([&]() { extension.cancel_mouse_mode(); });

    WindowData window;
    window.parent = HWND_DESKTOP;
    window.owner_thread_id = 1;
    window.wndproc = 0x401000;
    window.style = WS::OVERLAPPEDWINDOW | WS::VSCROLL | WS::HSCROLL | WS::VISIBLE;
    window.visible = true;
    window.rect = {550, 0, 850, 250};
    window.client_offset = {8, 31};
    window.client_rect = {0, 0, 267, 194};
    if (std::string_view(scenario).starts_with("fresh-rtl-")) {
        window.ex_style = nc_metrics::kWsExLayoutRtl;
        window.client_offset.x += nc_metrics::kScrollBar;
    }
    for (auto& scroll : window.scroll_bars) {
        scroll = {0, 100, 30, 10, true, true, true, 0};
    }
    const HWND hwnd = windows.create(window);
    const u32 axis = vertical ? 1 : 0;
    const auto post = [&](u32 message, i32 dy = 0) {
        MSG queued{};
        queued.hwnd = hwnd;
        queued.message = message;
        queued.pt = {pressed.x, pressed.y + dy};
        EXPECT_TRUE(queue.post_input(queued));
    };
    std::vector<std::string> saw;
    int moves = 0;
    const bool cancel_scroll = std::string_view(scenario).starts_with("cancel-");
    const auto cancel = [&]() {
        (void)dwp.def_window_proc(hwnd, 0x001F /* WM_CANCELMODE */, 0, 0);
    };
    sender.set_wndproc_callback([&](HWND target, u32 message, u64 w, u64 l, u64) -> u64 {
        EXPECT_EQ(target, hwnd);
        if (message == WM::SYSCOMMAND) return dwp.def_window_proc(hwnd, message, w, l);
        if (message == 0x0215) {
            saw.emplace_back(l == 0 ? "  recv scroll WM_CAPTURECHANGED new=null"
                                    : "  recv scroll WM_CAPTURECHANGED new=scroll");
            if (l == hwnd) post(WM::MOUSEMOVE, 20);
        } else if (message == 0x0114 || message == 0x0115) {
            const auto& scroll = windows.find(hwnd)->scroll_bars[axis];
            const u32 code = static_cast<u16>(w);
            char line[128];
            std::snprintf(line, sizeof line, "  recv scroll %s code=%u pos=%u l=%llu nPos=%d nTrackPos=%d",
                          message == 0x0115 ? "WM_VSCROLL" : "WM_HSCROLL", code,
                          static_cast<unsigned>(static_cast<u16>(w >> 16)),
                          static_cast<unsigned long long>(l), scroll.position, scroll.track_position);
            saw.emplace_back(line);
            if (saw.size() == 1 && !thumb) {
                if (cancel_scroll) cancel();
                else post(WM::LBUTTONUP);
            }
            if (thumb && code == 5 && ++moves == 2) {
                if (cancel_scroll) cancel();
                else post(WM::MOUSEMOVE, 40);
            } else if (thumb && code == 5 && moves == 3) {
                post(WM::LBUTTONUP);
            }
        }
        return 0;
    });

    std::jthread watchdog([&](std::stop_token stop) {
        std::condition_variable_any cv;
        std::mutex mutex;
        std::unique_lock lock(mutex);
        cv.wait_for(lock, stop, std::chrono::seconds(2), [] { return false; });
        if (!stop.stop_requested()) queue.post_quit(1, 1);
    });
    const u64 point = static_cast<u16>(pressed.x) | (u64{static_cast<u16>(pressed.y)} << 16);
    (void)dwp.def_window_proc(hwnd, WM::NCLBUTTONDOWN, vertical ? HT::VSCROLL : HT::HSCROLL, point);
    watchdog.request_stop();
    ThreadManager::set_current_thread_id(previous_thread);
    EXPECT_EQ(saw, expected);
    EXPECT_EQ(windows.get_capture(), NULL_HWND);
}

class FixedCursorHost final : public CursorHost {
public:
    explicit FixedCursorHost(Point position) : m_position(position) {}

    void get_native_cursor_pos(i32& x, i32& y) const override {
        x = m_position.x;
        y = m_position.y;
    }
    bool set_native_cursor_pos(i32, i32) override { return false; }
    bool set_cursor_clip(bool, i32, i32, i32, i32, const Rect&) override { return false; }
    void update_cursor_clip_screen(const Rect&) override {}
    bool get_cursor_clip(i32&, i32&, i32&, i32&) const override { return false; }
    u32 last_input_tick_count() const noexcept override { return 0; }

private:
    Point m_position;
};

void replay_mouse_tracking(const char* file, bool wide) {
    constexpr u32 hover = 1, leave = 2, nc = 0x10;
    constexpr u32 query = 0x40000000, cancel = 0x80000000;
    const u32 previous_thread = ThreadManager::get_current_thread_id_static();
    ThreadManager::set_current_thread_id(1);
    struct RestoreThread {
        u32 previous;
        ~RestoreThread() { ThreadManager::set_current_thread_id(previous); }
    } restore_thread{previous_thread};
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x1000, 0x2000, MemoryProtection::ReadWrite).is_ok());
    capsule::Vfs vfs;
    HwndManager windows;
    WindowClassManager classes;
    CocoaBridge bridge;
    MessageQueue queue;
    // Keep the sampled point fixed while the real hover deadline expires.
    const Point cursor{100, 100};
    FixedCursorHost cursor_host{cursor};
    User32ExtManager extension{memory, vfs, windows, classes, bridge, queue, {}, &cursor_host};

    WindowData window;
    window.parent = HWND_DESKTOP;
    window.owner_thread_id = 1;
    window.style = WS::VISIBLE;
    window.visible = true;
    window.rect = {cursor.x - 20, cursor.y - 20, cursor.x + 20, cursor.y + 20};
    window.client_rect = {0, 0, 40, 40};
    const HWND tracked = windows.create(window);
    window.owner_thread_id = 2;
    window.rect = {cursor.x + 60, cursor.y + 60, cursor.x + 100, cursor.y + 100};
    const HWND other = windows.create(window);
    const auto move = [&](u32 message, u64 hit, Point point) {
        MSG msg{};
        msg.hwnd = tracked;
        msg.message = message;
        msg.wParam = hit;
        msg.pt = point;
        msg.hardware_input = true;
        extension.observe_mouse_tracking_input(msg);
    };
    move(0x00A0, HT::CAPTION, cursor);

    cpu::CpuState cpu;
    if (wide) cpu.init_long_mode();
    else cpu.init_protected_mode();
    cpu.set_sp(0x1f00);
    constexpr GuestAddr request = 0x2100;
    const GuestAddr dwell_at = request + (wide ? 16 : 12);
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    const auto call = [&](HWND hwnd, u32 flags, u32 dwell) {
        EXPECT_TRUE(memory.write_u32(request, wide ? 24 : 16).is_ok());
        EXPECT_TRUE(memory.write_u32(request + 4, flags).is_ok());
        if (wide) {
            EXPECT_TRUE(memory.write_u64(request + 8, hwnd).is_ok());
            cpu.gpr.rcx = request;
        } else {
            EXPECT_TRUE(memory.write_u32(request + 8, hwnd).is_ok());
            EXPECT_TRUE(memory.write_u32(cpu.sp() + 4, request).is_ok());
        }
        EXPECT_TRUE(memory.write_u32(dwell_at, dwell).is_ok());
        set_last_error(0xdead);
        extension.impl_TrackMouseEvent(marshaler);
        return static_cast<u32>(cpu.gpr.rax);
    };
    struct Request { const char* name; HWND hwnd; u32 flags; u32 dwell = 777; };
    const Request requests[] = {
        {"query-empty", 0, query},
        {"outside-client", tracked, hover},
        {"query-after-client", 0, query},
        {"arm-nc", tracked, nc | hover | leave, 888},
        {"query-nc", 0, query},
        {"query-unknown-hwnd", 1, query},
        {"cancel-nc-as-client", tracked, cancel | hover},
        {"query-after-client-cancel", 0, query},
        {"cancel-nc-hover", tracked, cancel | nc | hover},
        {"query-after-hover-cancel", 0, query},
        {"cancel-nc-leave", tracked, cancel | nc | leave},
        {"query-after-leave-cancel", 0, query},
        {"zero-flags", tracked, 0},
        {"unknown-flag", tracked, 0x20},
        {"query-ignores-flags", tracked, query | nc | hover},
        {"nonclient-without-request", tracked, nc},
        {"cancel-without-request", tracked, cancel},
        {"arm-default-hover", tracked, nc | hover, 0xFFFFFFFFu},
        {"query-default-hover", 0, query},
        {"arm-zero-hover", tracked, nc | hover, 0},
        {"query-zero-hover", 0, query},
        {"cancel-hover-again", tracked, cancel | nc | hover, 0},
        {"arm-other-thread-window", other, leave, 0},
        {"query-other-thread-window", 0, query},
    };
    std::vector<std::string> rows;
    for (const auto& line : oracle_lines(file)) {
        if (line.starts_with("  track-state ")) rows.push_back(line);
    }
    ASSERT_EQ(rows.size(), std::size(requests));
    for (usize index = 0; index < rows.size(); ++index) {
        const auto& req = requests[index];
        SCOPED_TRACE(rows[index]);
        const u32 result = call(req.hwnd, req.flags, req.dwell);
        const u64 output = wide ? memory.read_u64(request + 8).value()
                                : memory.read_u32(request + 8).value();
        const char* who = output == tracked ? "top" : output == other ? "other" : "null";
        char line[160];
        std::snprintf(line, sizeof line, "  track-state %s -> %u err=%x flags=0x%x hwnd=%s dwell=%u",
                      req.name, result, get_last_error(), memory.read_u32(request + 4).value(),
                      who, memory.read_u32(dwell_at).value());
        EXPECT_EQ(rows[index], line);
    }

    ASSERT_EQ(call(tracked, nc | leave | hover, 1), 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(extension.poll_mouse_tracking(1));
    MSG msg{};
    ASSERT_TRUE(queue.peek(msg, tracked, WM::NCMOUSEHOVER, WM::NCMOUSEHOVER, PM::REMOVE));
    EXPECT_EQ(msg.wParam, HT::CAPTION);
    EXPECT_EQ(static_cast<i16>(msg.lParam), cursor.x);
    EXPECT_EQ(static_cast<i16>(msg.lParam >> 16), cursor.y);
    EXPECT_FALSE(extension.poll_mouse_tracking(1));
    move(0x00A0, HT::LEFT, {cursor.x + 1, cursor.y});
    EXPECT_FALSE(queue.peek(msg, tracked, WM::NCMOUSELEAVE, WM::NCMOUSELEAVE, PM::NOREMOVE));
    const Point client{cursor.x + 2, cursor.y + 2};
    move(WM::MOUSEMOVE, 0, client);
    ASSERT_TRUE(queue.peek(msg, tracked, WM::NCMOUSELEAVE, WM::NCMOUSELEAVE, PM::REMOVE));
    EXPECT_EQ(msg.wParam, 0u);
    EXPECT_EQ(msg.lParam, 0u);
    EXPECT_EQ(msg.pt.x, client.x);
    EXPECT_EQ(msg.pt.y, client.y);
    EXPECT_FALSE(queue.peek(msg, tracked, WM::NCMOUSELEAVE, WM::NCMOUSELEAVE, PM::NOREMOVE));
}

void replay_posted_points(const char* file, bool wide) {
    struct RestoreThread {
        u32 previous = ThreadManager::get_current_thread_id_static();
        ~RestoreThread() { ThreadManager::set_current_thread_id(previous); }
    } restore_thread;
    ThreadManager::set_current_thread_id(1);
    GuestMemory memory;
    ASSERT_TRUE(memory.map_region(0x1000, 0x2000, MemoryProtection::ReadWrite).is_ok());
    capsule::Vfs vfs;
    HwndManager windows;
    WindowClassManager classes;
    CocoaBridge bridge;
    MessageQueue queue;
    MessageSendManager sender{windows, queue, bridge};
    MessageLoopManager loop{windows, queue, bridge};
    User32ExtManager extension{memory, vfs, windows, classes, bridge, queue};
    loop.set_user32_ext_manager(&extension);
    WindowData window;
    window.parent = HWND_DESKTOP;
    window.owner_thread_id = 1;
    const HWND hwnd = windows.create(window);
    const auto exports = make_message_send_exports(sender);

    cpu::CpuState cpu;
    if (wide) cpu.init_long_mode();
    else cpu.init_protected_mode();
    cpu.set_sp(0x1f00);
    Marshaler marshaler(memory);
    marshaler.attach_cpu(cpu);
    const auto args = [&](u64 a, u64 b, u64 c, u64 d, u64 e = 0) {
        if (wide) {
            cpu.gpr.rcx = a;
            cpu.gpr.rdx = b;
            cpu.gpr.r8 = c;
            cpu.gpr.r9 = d;
            EXPECT_TRUE(memory.write_u64(cpu.sp() + 0x28, e).is_ok());
        } else {
            const u64 values[] = {a, b, c, d, e};
            for (usize index = 0; index < std::size(values); ++index) {
                EXPECT_TRUE(memory.write_u32(cpu.sp() + 4 + index * 4,
                                             static_cast<u32>(values[index])).is_ok());
            }
        }
    };
    constexpr GuestAddr result = 0x2100;
    const GuestAddr pt = result + (wide ? 36 : 20);
    constexpr u64 packed_mouse = 34u << 16 | static_cast<u16>(-21);
    const auto decode_point = [&](GuestAddr addr) {
        return Point{static_cast<i32>(memory.read_u32(addr).value()),
                     static_cast<i32>(memory.read_u32(addr + 4).value())};
    };
    Point sampled{};
    int checked = 0;
    for (const auto& line : oracle_lines(file)) {
        char label[32] = {}, target[16] = {};
        unsigned id = 0;
        int got = 0, x = 0, y = 0, pos_x = 0, pos_y = 0;
        if (std::sscanf(line.c_str(),
                        "%31s got=%d msg=0x%x target=%15s pt=(%d,%d) pos=(%d,%d)",
                        label, &got, &id, target, &x, &y, &pos_x, &pos_y) != 8) continue;
        const std::string_view name(label);
        SCOPED_TRACE(line);
        const bool hwndless = std::string_view(target) == "thread";
        const bool is_peek = name.starts_with("peek-");
        if (name == "peek-no-remove") {
            sampled = {x, y};
            ASSERT_TRUE(sender.post_message(hwnd, id, 0, 0, sampled));
        } else if (!is_peek) {
            const bool post_thread = name.starts_with("thread-");
            const bool ansi = name.ends_with("-a");
            const std::string_view export_name = post_thread
                ? (ansi ? "PostThreadMessageA" : "PostThreadMessageW")
                : (ansi ? "PostMessageA" : "PostMessageW");
            const auto entry = std::find_if(exports.entries.begin(), exports.entries.end(),
                [export_name](const auto& item) { return item.name == export_name; });
            ASSERT_NE(entry, exports.entries.end());
            args(post_thread ? 1u : (hwndless ? 0u : hwnd), id, 0, packed_mouse);
            bridge.get_native_cursor_pos(sampled.x, sampled.y);
            entry->handler(marshaler);
            ASSERT_EQ(marshaler.return_value(), 1u);
        }
        const HWND filter = hwndless ? static_cast<HWND>(-1) : hwnd;
        MSG queued{};
        ASSERT_TRUE(queue.peek(queued, filter, id, id, PM::NOREMOVE));
        args(result, filter, id, id, name == "peek-no-remove" ? PM::NOREMOVE : PM::REMOVE);
        if (is_peek) impl_PeekMessageW(marshaler, loop);
        else impl_GetMessageW(marshaler, loop);
        EXPECT_EQ(marshaler.return_value(), static_cast<u64>(got));
        const bool literal = is_peek || (x == -21 && y == 34);
        const Point expected = literal ? Point{x, y} : sampled;
        const auto actual = decode_point(pt);
        EXPECT_EQ(actual.x, expected.x);
        EXPECT_EQ(actual.y, expected.y);
        ASSERT_EQ(pos_x, x);
        ASSERT_EQ(pos_y, y);
        extension.impl_GetMessagePos(marshaler);
        EXPECT_EQ(static_cast<i16>(marshaler.return_value()), static_cast<i16>(expected.x));
        EXPECT_EQ(static_cast<i16>(marshaler.return_value() >> 16), static_cast<i16>(expected.y));
        ++checked;
    }
    EXPECT_EQ(checked, 9) << file;
}

void replay_capture_refresh(const char* file, bool wide) {
    struct Scenario {
        std::string name, before, after, changed, target;
        Point at{}, point{}, expected_screen{};
        u32 message = 0;
        i32 hit = 0;
    };
    std::vector<Scenario> scenarios;
    {
        Scenario* current = nullptr;
        for (const auto& line : oracle_lines(file)) {
            if (line.starts_with("case ")) {
                current = line.starts_with("case cap-refresh-")
                    ? &scenarios.emplace_back() : nullptr;
                if (current != nullptr) current->name = line.substr(5);
            }
            if (current == nullptr) continue;
            char who[16], tag[16];
            if (std::sscanf(line.c_str(), "  capture before=%15s at=(%d,%d)",
                            who, &current->at.x, &current->at.y) == 3) {
                current->before = who;
            } else if (std::sscanf(line.c_str(), "  capture after=%15s", who) == 1) {
                current->after = who;
            } else if (std::sscanf(line.c_str(), "  recv top WM_CAPTURECHANGED new=%15s", who) == 1) {
                current->changed = who;
            } else if (line.starts_with("  get") &&
                (std::sscanf(line.c_str(), "  %15s %15s nc msg=0x%x hit=%d at=(%d,%d) pt=(%d,%d)",
                             tag, who, &current->message, &current->hit, &current->point.x,
                             &current->point.y, &current->expected_screen.x, &current->expected_screen.y) == 8 ||
                 std::sscanf(line.c_str(), "  %15s %15s msg=0x%x w=0x%*x client=(%d,%d) pt=(%d,%d)",
                             tag, who, &current->message, &current->point.x, &current->point.y,
                             &current->expected_screen.x, &current->expected_screen.y) == 7)) {
                EXPECT_TRUE(current->target.empty()) << current->name;
                current->target = who;
            }
        }
    }
    ASSERT_EQ(scenarios.size(), 10u) << file;

    struct RestoreThread {
        u32 previous = ThreadManager::get_current_thread_id_static();
        ~RestoreThread() { ThreadManager::set_current_thread_id(previous); }
    } restore_thread;
    for (const auto& scenario : scenarios) {
        SCOPED_TRACE(scenario.name);
        ThreadManager::set_current_thread_id(1);
        GuestMemory memory;
        ASSERT_TRUE(memory.map_region(0x1000, 0x1000, MemoryProtection::ReadWrite).is_ok());
        capsule::Vfs vfs;
        ProbeWindows windows;
        WindowClassManager classes;
        CocoaBridge bridge;
        MessageQueue queue;
        MessageSendManager sender{windows.mgr, queue, bridge};
        MessageLoopManager loop{windows.mgr, queue, bridge};
        const Point cursor{500, 450};
        FixedCursorHost cursor_host{cursor};
        User32ExtManager extension{memory, vfs, windows.mgr, classes, bridge, queue, {}, &cursor_host};
        extension.set_message_send_manager(&sender);
        loop.set_user32_ext_manager(&extension);
        const Point displacement{cursor.x - scenario.at.x - 200, cursor.y - scenario.at.y - 200};
        for (const auto& [name, hwnd] : windows.by_name) {
            (void)name;
            auto* window = windows.mgr.find(hwnd);
            window->wndproc = 0x401000;
            if (window->parent == HWND_DESKTOP) {
                window->rect.left += displacement.x;
                window->rect.right += displacement.x;
                window->rect.top += displacement.y;
                window->rect.bottom += displacement.y;
            }
        }
        const auto window_named = [&](const std::string& name) {
            return name == "null" ? NULL_HWND : windows.by_name.at(name);
        };
        std::vector<HWND> capture_changed;
        int low_level = 0;
        queue.set_input_filter([&](const MSG&, bool) {
            ++low_level;
            return false;
        });
        sender.set_wndproc_callback([&](HWND hwnd, u32 message, u64, u64 lparam, u64) -> u64 {
            if (message == 0x0215) {
                EXPECT_EQ(hwnd, window_named("top"));
                capture_changed.push_back(static_cast<HWND>(lparam));
            }
            if (message == WM::NCHITTEST) return scenario.hit == 0 ? HT::CLIENT : scenario.hit;
            return 0;
        });
        cpu::CpuState cpu;
        if (wide) cpu.init_long_mode();
        else cpu.init_protected_mode();
        cpu.set_sp(0x1e00);
        Marshaler marshaler(memory);
        marshaler.attach_cpu(cpu);
        const auto capture = [&](HWND hwnd) {
            if (wide) cpu.gpr.rcx = hwnd;
            else EXPECT_TRUE(memory.write_u32(cpu.sp() + 4, hwnd).is_ok());
            extension.impl_SetCapture(marshaler);
        };
        ASSERT_FALSE(scenario.before.empty());
        ASSERT_FALSE(scenario.after.empty());
        if (scenario.before != "null") capture(window_named(scenario.before));
        ASSERT_TRUE(queue.empty());
        if (scenario.name.ends_with("set-null")) capture(NULL_HWND);
        else if (scenario.name.ends_with("change")) capture(window_named("A"));
        else if (scenario.name.ends_with("acquire")) capture(window_named("top"));
        else extension.impl_ReleaseCapture(marshaler);
        EXPECT_EQ(windows.mgr.get_capture(), window_named(scenario.after));
        if (scenario.changed.empty()) EXPECT_TRUE(capture_changed.empty());
        else EXPECT_EQ(capture_changed, (std::vector<HWND>{window_named(scenario.changed)}));
        EXPECT_EQ(low_level, 0);
        if (scenario.target.empty()) {
            EXPECT_TRUE(queue.empty());
            continue;
        }
        ThreadManager::set_current_thread_id(scenario.target == "other" ? 2 : 1);
        MSG message{};
        ASSERT_TRUE(loop.peek_message(message, 0, 0, 0, PM::REMOVE));
        EXPECT_EQ(message.hwnd, window_named(scenario.target));
        EXPECT_EQ(message.message, scenario.message);
        EXPECT_TRUE(message.hardware_input);
        EXPECT_EQ(message.pt.x - displacement.x - 200, scenario.expected_screen.x);
        EXPECT_EQ(message.pt.y - displacement.y - 200, scenario.expected_screen.y);
        const Point origin = scenario.hit == 0
            ? Point{} : Point{200 + displacement.x, 200 + displacement.y};
        EXPECT_EQ(static_cast<i16>(message.lParam), scenario.point.x + origin.x);
        EXPECT_EQ(static_cast<i16>(message.lParam >> 16), scenario.point.y + origin.y);
        EXPECT_TRUE(queue.empty());
    }
}

} // namespace

TEST(NcInputOracle, TransparentPassesBeneathX64) { replay_transparent("ncinput_probe64.expected"); }
TEST(NcInputOracle, TransparentPassesBeneathX86) { replay_transparent("ncinput_probe32.expected"); }
TEST(NcInputOracle, DefWindowProcSysCommandsX64) { replay_nc_commands("ncinput_probe64.expected"); }
TEST(NcInputOracle, DefWindowProcSysCommandsX86) { replay_nc_commands("ncinput_probe32.expected"); }
TEST(NcInputOracle, MessageFiltersMatchRoutedMouseInputX64) { replay_nc_filters("ncinput_probe64.expected"); }
TEST(NcInputOracle, MessageFiltersMatchRoutedMouseInputX86) { replay_nc_filters("ncinput_probe32.expected"); }
TEST(NcInputOracle, ScrollbarTrackingMatchesWindows) {
    for (const char* file : {"ncinput_probe32.expected", "ncinput_probe64.expected"}) {
        SCOPED_TRACE(file);
        replay_scroll_tracking(file, "sb-v-up-arrow", {833, 39}, true, false);
        replay_scroll_tracking(file, "sb-h-left-arrow", {566, 233}, false, false);
        replay_scroll_tracking(file, "sb-v-thumb-drag", {833, 103}, true, true);
        replay_scroll_tracking(file, "cancel-arrow", {833, 39}, true, false);
        replay_scroll_tracking(file, "cancel-thumb", {833, 103}, true, true);
        replay_scroll_tracking(file, "fresh-rtl-h-left", {583, 233}, false, false);
        replay_scroll_tracking(file, "fresh-rtl-h-right", {834, 233}, false, false);
    }
}
TEST(NcInputOracle, TrackMouseEventNonClientX64) { replay_mouse_tracking("ncinput_probe64.expected", true); }
TEST(NcInputOracle, TrackMouseEventNonClientX86) { replay_mouse_tracking("ncinput_probe32.expected", false); }
TEST(NcInputOracle, PostedMessageCoordinatesX64) { replay_posted_points("post_message_point_probe64.expected", true); }
TEST(NcInputOracle, PostedMessageCoordinatesX86) { replay_posted_points("post_message_point_probe32.expected", false); }
TEST(NcInputOracle, CaptureReleaseRefreshesPointerX64) { replay_capture_refresh("ncinput_probe64.expected", true); }
TEST(NcInputOracle, CaptureReleaseRefreshesPointerX86) { replay_capture_refresh("ncinput_probe32.expected", false); }
