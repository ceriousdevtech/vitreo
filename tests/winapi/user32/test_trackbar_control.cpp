// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_trackbar_control.cpp
/// @brief msctls_trackbar32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values are read from the Windows 11 measurements
/// (tests/oracle_data/trackbar_probe64.expected, trackbar_geometry_probe64
/// and trackbar_ticks_redraw_probe64; x86 = x64): defaults, the position and
/// range rules, ticks, selection, every geometry row of the sweep, the
/// keyboard and mouse notifications, and the custom-draw stages.

#include <gtest/gtest.h>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <vitreo/common.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/user32/messages/control_trackbar.hpp>
#include <winapi/user32/messages/message_send.hpp>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;
using namespace vitreo::winapi::tbar;

namespace {

constexpr u32 WM_CREATE = 0x1, WM_NOTIFY = 0x4E, WM_HSCROLL = 0x114, WM_VSCROLL = 0x115, WM_KEYDOWN = 0x100,
              WM_KEYUP = 0x101, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_MOUSEMOVE = 0x200,
              WM_CTLCOLORSTATIC = 0x138, WM_PRINTCLIENT = 0x318, WM_GETDLGCODE = 0x87;
constexpr u64 kParentProc = 0x401000;

std::vector<std::string> oracle(const char* name) {
    std::string path = __FILE__;
    path = path.substr(0, path.rfind("/winapi/user32/")) + "/oracle_data/" + name;
    std::ifstream in(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    EXPECT_FALSE(lines.empty()) << path;
    return lines;
}

std::string oracle_line(const char* name, const std::string& prefix) {
    for (const auto& l : oracle(name)) {
        if (l.rfind(prefix, 0) == 0) return l;
    }
    ADD_FAILURE() << "no line " << prefix;
    return {};
}

class TrackbarControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000, RECTP = DATA + 0x100;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64 wp, u64 lp, u64) -> u64 {
            char b[96];
            if (h != parent) return 0;
            if (msg == WM_HSCROLL || msg == WM_VSCROLL) {
                std::snprintf(b, sizeof b, "%s(%u,%u)", msg == WM_HSCROLL ? "H" : "V",
                              static_cast<unsigned>(wp & 0xFFFF), static_cast<unsigned>((wp >> 16) & 0xFFFF));
                log.push_back(b);
            } else if (msg == WM_NOTIFY) {
                const i32 code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
                if (code == NM_CUSTOMDRAW) {
                    const u32 stage = memory.read_u32(lp + (x64() ? 24 : 12)).value();
                    std::snprintf(b, sizeof b, "CD(%x)", stage);
                    log.push_back(b);
                    return custom_draw_return && stage == 1 ? custom_draw_return : 0;
                }
                if (code == TRBN_THUMBPOSCHANGING) {
                    const u32 base = x64() ? 24 : 12;
                    std::snprintf(b, sizeof b, "TRBN(%u,%d)", memory.read_u32(lp + base).value(),
                                  static_cast<i32>(memory.read_u32(lp + base + 4).value()));
                    log.push_back(b);
                    return 0;
                }
                std::snprintf(b, sizeof b, "N(%d)", code);
                log.push_back(b);
            } else if (msg == WM_CTLCOLORSTATIC) {
                log.push_back("CTLCOLORSTATIC");
            }
            return 0;
        });
        WindowData p;
        p.class_name = L"parent";
        p.style = 0x00CF0000;
        p.wndproc = kParentProc;
        p.rect = {0, 0, 640, 480};
        p.client_rect = p.rect;
        parent = hwnd_mgr.create(p);
    }

    bool x64() const { return GetParam(); }

    HWND make(u32 style, i32 cx, i32 cy) {
        WindowData d;
        d.class_name = L"msctls_trackbar32";
        d.style = 0x50000000 | style;
        d.parent = parent;
        d.ctrl_id = 77;
        d.visible = true;
        d.enabled = true;
        d.rect = {10, 10, 10 + cx, 10 + cy};
        d.client_rect = {0, 0, cx, cy};
        const HWND h = hwnd_mgr.create(d);
        (void)send(h, WM_CREATE, 0, 0);
        return h;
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
    i32 sendi(HWND h, u32 msg, u64 wp, u64 lp) { return static_cast<i32>(static_cast<u32>(send(h, msg, wp, lp))); }
    std::string rect(HWND h, u32 msg) {
        (void)send(h, msg, 0, RECTP);
        char b[64];
        std::snprintf(b, sizeof b, "%d,%d,%d,%d", static_cast<i32>(memory.read_u32(RECTP).value()),
                      static_cast<i32>(memory.read_u32(RECTP + 4).value()),
                      static_cast<i32>(memory.read_u32(RECTP + 8).value()),
                      static_cast<i32>(memory.read_u32(RECTP + 12).value()));
        return b;
    }
    std::string joined() {
        std::string s;
        for (const auto& e : log) s += (s.empty() ? "" : ",") + e;
        return s;
    }
    static u64 pt(i32 x, i32 y) { return (static_cast<u64>(static_cast<u16>(y)) << 16) | static_cast<u16>(x); }

    GuestMemory memory;
    cpu::CpuState cpu;
    Marshaler marshaler{memory};
    HandleTable handles;
    GdiManager gdi{handles};
    HwndManager hwnd_mgr;
    MessageQueue queue;
    CocoaBridge bridge;
    MessageSendManager msm{hwnd_mgr, queue, bridge};
    HWND parent = 0;
    std::vector<std::string> log;
    u64 custom_draw_return = 0;
};

INSTANTIATE_TEST_SUITE_P(Bitness, TrackbarControlTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace

TEST_P(TrackbarControlTest, DefaultsAndValueRules) {
    const HWND t = make(0, 200, 30);
    char b[256];
    std::snprintf(b, sizeof b, "defaults min=%d max=%d pos=%d page=%d line=%d numtics=%d selstart=%d selend=%d",
                  sendi(t, TBM_GETRANGEMIN, 0, 0), sendi(t, TBM_GETRANGEMAX, 0, 0), sendi(t, TBM_GETPOS, 0, 0),
                  sendi(t, TBM_GETPAGESIZE, 0, 0), sendi(t, TBM_GETLINESIZE, 0, 0), sendi(t, TBM_GETNUMTICS, 0, 0),
                  sendi(t, TBM_GETSELSTART, 0, 0), sendi(t, TBM_GETSELEND, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "defaults ").rfind(b, 0), 0u) << b;
    (void)send(t, TBM_SETPOS, 1, 500);
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "setpos500"), "setpos500 -> " + std::to_string(sendi(t, TBM_GETPOS, 0, 0)));
    (void)send(t, TBM_SETPOS, 1, static_cast<u32>(-5));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "setpos-5"), "setpos-5 -> " + std::to_string(sendi(t, TBM_GETPOS, 0, 0)));
    (void)send(t, TBM_SETPOS, 1, 60);
    (void)send(t, TBM_SETRANGE, 1, (50u << 16) | 10u);
    std::snprintf(b, sizeof b, "range10_50 pos=%d min=%d max=%d", sendi(t, TBM_GETPOS, 0, 0),
                  sendi(t, TBM_GETRANGEMIN, 0, 0), sendi(t, TBM_GETRANGEMAX, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "range10_50"), b);
    (void)send(t, TBM_SETRANGEMIN, 1, 40);
    (void)send(t, TBM_SETRANGEMAX, 1, 30);
    std::snprintf(b, sizeof b, "min40_max30 pos=%d min=%d max=%d", sendi(t, TBM_GETPOS, 0, 0),
                  sendi(t, TBM_GETRANGEMIN, 0, 0), sendi(t, TBM_GETRANGEMAX, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "min40_max30"), b);
    (void)send(t, TBM_SETRANGE, 1, 100u << 16);
    (void)send(t, TBM_SETPOS, 1, 25);
    std::snprintf(b, sizeof b, "ret setpagesize=%d setlinesize=%d", sendi(t, TBM_SETPAGESIZE, 0, 7), sendi(t, TBM_SETLINESIZE, 0, 3));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "ret setpagesize="), b);
    std::snprintf(b, sizeof b, "ret setpagesize2=%d setlinesize2=%d", sendi(t, TBM_SETPAGESIZE, 0, 20), sendi(t, TBM_SETLINESIZE, 0, 1));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "ret setpagesize2="), b);
    (void)send(t, TBM_SETSEL, 1, (70u << 16) | 20u);
    std::snprintf(b, sizeof b, "setsel start=%d end=%d", sendi(t, TBM_GETSELSTART, 0, 0), sendi(t, TBM_GETSELEND, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "setsel "), b);
    (void)send(t, TBM_CLEARSEL, 1, 0);
    std::snprintf(b, sizeof b, "clearsel start=%d end=%d", sendi(t, TBM_GETSELSTART, 0, 0), sendi(t, TBM_GETSELEND, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "clearsel "), b);
    std::snprintf(b, sizeof b, "setthumblength_nofixed ret=%d len=%d", sendi(t, TBM_SETTHUMBLENGTH, 30, 0),
                  sendi(t, TBM_GETTHUMBLENGTH, 0, 0));
    EXPECT_EQ(oracle_line("trackbar_probe64.expected", "setthumblength_nofixed"), b);
    EXPECT_EQ(send(t, WM_GETDLGCODE, 0, 0), 1u);
    EXPECT_EQ(send(t, TBM_GETUNICODEFORMAT, 0, 0), 1u);
}

TEST_P(TrackbarControlTest, GeometryMatchesEveryMeasuredRow) {
    const std::regex row(R"((\S+) s=(\w+) (\d+)x(\d+) f=(\d+) p=(\d+) len=(\d+) ch=(\S+) th=(\S+))");
    int checked = 0, skipped = 0;
    for (const auto& line : oracle("trackbar_geometry_probe64.expected")) {
        std::smatch mt;
        if (!std::regex_match(line, mt, row)) continue;
        const u32 style = static_cast<u32>(std::stoul(mt[2].str(), nullptr, 16));
        // Not modelled (control_trackbar.hpp): TBS_BOTH | TBS_ENABLESELRANGE's
        // automatic thumb length.
        if ((style & (TBS_BOTH | TBS_ENABLESELRANGE)) == (TBS_BOTH | TBS_ENABLESELRANGE)) { ++skipped; continue; }
        const i32 cx = std::stoi(mt[3].str()), cy = std::stoi(mt[4].str());
        const i32 fixed = std::stoi(mt[5].str()), pos = std::stoi(mt[6].str());
        const HWND t = make(style | (fixed ? TBS_FIXEDLENGTH : 0), cx, cy);
        if (fixed) (void)send(t, TBM_SETTHUMBLENGTH, static_cast<u64>(fixed), 0);
        (void)send(t, TBM_SETPOS, 1, static_cast<u64>(pos));
        EXPECT_EQ(std::to_string(sendi(t, TBM_GETTHUMBLENGTH, 0, 0)), mt[7].str()) << line;
        EXPECT_EQ(rect(t, TBM_GETCHANNELRECT), mt[8].str()) << line;
        EXPECT_EQ(rect(t, TBM_GETTHUMBRECT), mt[9].str()) << line;
        ++checked;
    }
    EXPECT_GT(checked, 600);
    EXPECT_EQ(skipped, 39);
}

TEST_P(TrackbarControlTest, TicksAndSelectionAsMeasured) {
    const auto lines = oracle("trackbar_ticks_redraw_probe64.expected");
    const auto expect = [&](const std::string& prefix, const std::string& got) {
        for (const auto& l : lines) {
            if (l.rfind(prefix, 0) == 0) { EXPECT_EQ(l, got); return; }
        }
        ADD_FAILURE() << prefix;
    };
    const auto tics = [&](const char* tag, HWND t) {
        const i32 n = sendi(t, TBM_GETNUMTICS, 0, 0);
        std::string s = std::string(tag) + " numtics=" + std::to_string(n);
        for (i32 i = 0; i < n + 1 && i < 14; ++i) {
            s += " [" + std::to_string(i) + ":" + std::to_string(sendi(t, TBM_GETTIC, i, 0)) + "/" +
                 std::to_string(sendi(t, TBM_GETTICPOS, i, 0)) + "]";
        }
        const u64 p = send(t, TBM_GETPTICS, 0, 0);
        s += std::string(" ptics=") + (p ? "set" : "null");
        if (p && n > 2) s += " p0=" + std::to_string(memory.read_u32(static_cast<GuestAddr>(p)).value());
        return s;
    };
    for (const u32 st : {0u, TBS_AUTOTICKS, TBS_NOTICKS, TBS_AUTOTICKS | TBS_NOTICKS}) {
        char tag[32];
        const HWND t = make(st, 200, 30);
        std::snprintf(tag, sizeof tag, "s%x_new", st);
        expect(tag, tics(tag, t));
        char b[128];
        const i32 r1 = sendi(t, TBM_SETTIC, 0, 30), r2 = sendi(t, TBM_SETTIC, 0, 70), r3 = sendi(t, TBM_SETTIC, 0, 30),
                  r4 = sendi(t, TBM_SETTIC, 0, 0), r5 = sendi(t, TBM_SETTIC, 0, 100), r6 = sendi(t, TBM_SETTIC, 0, 101);
        std::snprintf(b, sizeof b, "s%x settic 30=%d 70=%d 30again=%d 0=%d 100=%d 101=%d", st, r1, r2, r3, r4, r5, r6);
        expect(std::string(b).substr(0, std::string(b).find(' ') + 7), b);
        std::snprintf(tag, sizeof tag, "s%x_settic", st);
        expect(tag, tics(tag, t));
        (void)send(t, TBM_SETTICFREQ, 25, 0);
        std::snprintf(tag, sizeof tag, "s%x_freq25", st);
        expect(tag, tics(tag, t));
        (void)send(t, TBM_CLEARTICS, 1, 0);
        std::snprintf(tag, sizeof tag, "s%x_clear", st);
        expect(tag, tics(tag, t));
        (void)send(t, TBM_SETRANGE, 1, 10u << 16);
        std::snprintf(tag, sizeof tag, "s%x_range10", st);
        expect(tag, tics(tag, t));
    }
    const HWND t = make(TBS_ENABLESELRANGE, 200, 30);
    const auto sel = [&](const char* tag) {
        return std::string(tag) + " " + std::to_string(sendi(t, TBM_GETSELSTART, 0, 0)) + ".." +
               std::to_string(sendi(t, TBM_GETSELEND, 0, 0));
    };
    (void)send(t, TBM_SETSEL, 1, (70u << 16) | 20u);
    expect("sel setsel", sel("sel setsel"));
    (void)send(t, TBM_SETSELSTART, 1, 80);
    expect("sel start80", sel("sel start80"));
    (void)send(t, TBM_SETSELEND, 1, 150);
    expect("sel end150", sel("sel end150"));
    (void)send(t, TBM_SETSEL, 1, (10u << 16) | 90u);
    expect("sel 90_10", sel("sel 90_10"));
    (void)send(t, TBM_SETSEL, 1, (70u << 16) | 20u);
    (void)send(t, TBM_SETRANGE, 1, (60u << 16) | 30u);
    expect("sel range30_60", sel("sel range30_60"));
    (void)send(t, TBM_CLEARSEL, 1, 0);
    expect("sel clear", sel("sel clear"));
}

TEST_P(TrackbarControlTest, KeyboardMouseAndCustomDraw) {
    // Without a painting manager nothing repaints here, so the measured
    // CTLCOLORSTATIC / CD entries between the steps are not expected.
    const auto strip = [](std::string s) {
        for (const char* drop : {"CTLCOLORSTATIC,", "CD(1,0,0.0.0.0,st=10),", "CD(1,0,0.0.0.0,st=0),"}) {
            for (usize at; (at = s.find(drop)) != std::string::npos;) s.erase(at, std::strlen(drop));
        }
        return s;
    };
    const HWND t = make(TBS_NOTIFYBEFOREMOVE, 200, 30);
    const struct { const char* name; u32 vk; } keys[] = {{"right", 0x27}, {"left", 0x25}, {"up", 0x26}, {"down", 0x28},
                                                        {"prior", 0x21}, {"next", 0x22}, {"home", 0x24}, {"end", 0x23}};
    for (const auto& k : keys) {
        (void)send(t, TBM_SETPOS, 1, 50);
        log.clear();
        (void)send(t, WM_KEYDOWN, k.vk, 0);
        (void)send(t, WM_KEYUP, k.vk, 0xC0000001u);
        const std::string got = std::string("key_") + k.name + " pos=" + std::to_string(sendi(t, TBM_GETPOS, 0, 0)) +
                                " log=" + joined();
        EXPECT_EQ(strip(oracle_line("trackbar_probe64.expected", std::string("key_") + k.name + " ")), got);
    }
    // Drag the thumb from its centre 40 pixels right, then past the end.
    (void)send(t, TBM_SETPOS, 1, 50);
    (void)send(t, TBM_GETTHUMBRECT, 0, RECTP);
    const i32 tx = (static_cast<i32>(memory.read_u32(RECTP).value()) + static_cast<i32>(memory.read_u32(RECTP + 8).value())) / 2;
    log.clear();
    (void)send(t, WM_LBUTTONDOWN, 1, pt(tx, 11));
    (void)send(t, WM_MOUSEMOVE, 1, pt(tx + 40, 11));
    (void)send(t, WM_MOUSEMOVE, 1, pt(tx + 400, 11));
    (void)send(t, WM_LBUTTONUP, 0, pt(tx + 400, 11));
    std::string drag = strip(oracle_line("trackbar_probe64.expected", "drag "));
    // The two trailing repaints after the button up are not produced here either.
    EXPECT_EQ(drag, "drag pos=" + std::to_string(sendi(t, TBM_GETPOS, 0, 0)) + " log=" + joined());
    // A channel click right of the thumb pages down once.
    const HWND c = make(0, 200, 30);
    (void)send(c, TBM_SETPOS, 1, 50);
    log.clear();
    (void)send(c, WM_LBUTTONDOWN, 1, pt(180, 11));
    (void)send(c, WM_LBUTTONUP, 0, pt(180, 11));
    EXPECT_EQ(oracle_line("trackbar_ticks_redraw_probe64.expected", "click_right0 "),
              "click_right0 pos=" + std::to_string(sendi(c, TBM_GETPOS, 0, 0)) + " log=" + joined());
    // TBM_SETPOSNOTIFY.
    log.clear();
    (void)send(c, TBM_SETPOSNOTIFY, 0, 42);
    EXPECT_EQ(oracle_line("trackbar_ticks_redraw_probe64.expected", "setposnotify "),
              "setposnotify pos=" + std::to_string(sendi(c, TBM_GETPOS, 0, 0)) + " log=" + joined());
    // Custom draw on paint: WM_CTLCOLORSTATIC, then CDDS_PREPAINT only, and
    // CDDS_POSTPAINT when asked (comctl32 v6 sends no item stages).
    msm.set_common_controls_v6(true);
    const u32 dc = static_cast<u32>(gdi.create_compatible_dc(0));
    log.clear();
    (void)send(c, WM_PRINTCLIENT, dc, 0);
    EXPECT_EQ(joined(), "CTLCOLORSTATIC,CD(1)");
    custom_draw_return = 0x20 | 0x10;  // CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT
    log.clear();
    (void)send(c, WM_PRINTCLIENT, dc, 0);
    EXPECT_EQ(joined(), "CTLCOLORSTATIC,CD(1),CD(2)");
}
