// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_toolbar_control.cpp
/// @brief ToolbarWindow32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values come from Microsoft Learn ("Toolbar Control Reference")
/// and commctrl.h, and the default 23x22 button from comctl_bars_probe
/// (tests/oracle_data/comctl_bars_probe{32,64}.expected tbex_empty):
///  - NM_LDOWN (toolbar): sent on the press, after TBN_DROPDOWN; TRUE stops
///    the control's processing;
///  - NM_CLICK (toolbar): the click sends WM_COMMAND(idCommand, hwndToolbar)
///    to the parent, and NM_CLICK after the WM_COMMAND;
///  - BTNS_CHECK toggles, BTNS_CHECKGROUP checks one of its group;
///  - NM_CUSTOMDRAW (toolbar): the stages CDRF_NOTIFYITEMDRAW /
///    CDRF_NOTIFYPOSTPAINT ask for; dwItemSpec the command identifier,
///    lItemlParam the button data;
///  - TBN_DROPDOWN: a separate arrow (TBSTYLE_EX_DRAWDDARROWS) sends it only
///    from the arrow, the main part sends WM_COMMAND; BTNS_WHOLEDROPDOWN and a
///    plain BTNS_DROPDOWN from the whole button; TBDDRET_TREATPRESSED treats
///    the button like a regular one;
///  - TB_GETITEMDROPDOWNRECT: always nonzero;
///  - TBN_HOTITEMCHANGE / NMTBHOTITEM: HICF_ENTERING with no previous hot
///    item, HICF_LEAVING with none after, nonzero return vetoes; TB_SETHOTITEM
///    returns the previous index; TB_SETHOTITEM2 passes its HICF_ flags;
///  - TB_SETINSERTMARK / TB_GETINSERTMARK / TB_INSERTMARKHITTEST / colour.
/// The order of NM_RELEASEDCAPTURE and the arrow width are PENDING
/// MEASUREMENT and deliberately not asserted.

#include <gtest/gtest.h>
#include <core/cpu/state/cpu_state.hpp>
#include <core/memory/guest_memory.hpp>
#include <vitreo/common.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/user32/messages/message_send.hpp>

#include <string>
#include <tuple>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

constexpr u32 WM_USER = 0x400;
constexpr u32 TB_CHECKBUTTON = WM_USER + 2, TB_ISBUTTONCHECKED = WM_USER + 10,
              TB_BUTTONCOUNT = WM_USER + 24, TB_GETITEMRECT = WM_USER + 29, TB_BUTTONSTRUCTSIZE = WM_USER + 30,
              TB_ADDBUTTONSW = WM_USER + 68, TB_GETHOTITEM = WM_USER + 71, TB_SETHOTITEM = WM_USER + 72,
              TB_GETINSERTMARK = WM_USER + 79, TB_SETINSERTMARK = WM_USER + 80,
              TB_INSERTMARKHITTEST = WM_USER + 81, TB_SETEXTENDEDSTYLE = WM_USER + 84,
              TB_SETINSERTMARKCOLOR = WM_USER + 88, TB_GETINSERTMARKCOLOR = WM_USER + 89,
              TB_SETHOTITEM2 = WM_USER + 94, TB_GETITEMDROPDOWNRECT = WM_USER + 103;
constexpr u32 WM_NOTIFY = 0x4E, WM_COMMAND = 0x111, WM_PRINTCLIENT = 0x318, WM_PAINT = 0x0F,
              WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_MOUSELEAVE = 0x2A3;
constexpr i32 NM_CLICK = -2, NM_CUSTOMDRAW = -12, NM_LDOWN = -20;
constexpr i32 TBN_DROPDOWN = -710, TBN_HOTITEMCHANGE = -713;
constexpr u32 TBDDRET_TREATPRESSED = 2;
constexpr u32 HICF_OTHER = 0, HICF_MOUSE = 1, HICF_ARROWKEYS = 2, HICF_ENTERING = 0x10, HICF_LEAVING = 0x20;
constexpr u8 BTNS_CHECK = 0x02, BTNS_CHECKGROUP = 0x06, BTNS_DROPDOWN = 0x08, BTNS_WHOLEDROPDOWN = 0x80;
constexpr u8 TBSTATE_ENABLED = 0x04;
constexpr u32 TBSTYLE_EX_DRAWDDARROWS = 0x1, TBIMHT_AFTER = 0x1;
constexpr u32 CDIS_DISABLED = 0x4, CDIS_CHECKED = 0x8;
// WS_CHILD | WS_VISIBLE | TBSTYLE_FLAT | CCS_NODIVIDER | CCS_NORESIZE.
constexpr u32 kStyle = 0x50000000u | 0x0800u | 0x40u | 0x4u;
constexpr u64 kParentProc = 0x401000;

struct Seen {
    HWND hwnd;
    u32 msg;
    u64 wp, lp;
    i32 code;
    i64 spec;       ///< NMMOUSE.dwItemSpec / NMTOOLBAR.iItem / NMCUSTOMDRAW.dwItemSpec
    u32 stage;
    u32 item_state;
    u64 item_lparam;
    i32 id_old, id_new;
    u32 hot_flags;
};

class ToolbarControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr BUTTONS = DATA, RECTP = DATA + 0x400, MARK = DATA + 0x500, PT = DATA + 0x540;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64 wp, u64 lp, u64) -> u64 {
            Seen s{h, msg, wp, lp, 0, 0, 0, 0, 0, 0, 0, 0};
            if (msg == WM_NOTIFY) {
                const u32 b = x64() ? 24 : 12;
                s.code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
                if (s.code == NM_CUSTOMDRAW) {
                    s.stage = memory.read_u32(lp + b).value();
                    s.spec = static_cast<i64>(ptr(lp + (x64() ? 56 : 36)));
                    s.item_state = memory.read_u32(lp + (x64() ? 64 : 40)).value();
                    s.item_lparam = ptr(lp + (x64() ? 72 : 44));
                } else if (s.code == TBN_HOTITEMCHANGE) {
                    s.id_old = static_cast<i32>(memory.read_u32(lp + b).value());
                    s.id_new = static_cast<i32>(memory.read_u32(lp + b + 4).value());
                    s.hot_flags = memory.read_u32(lp + b + 8).value();
                } else if (s.code == TBN_DROPDOWN) {
                    s.spec = static_cast<i32>(memory.read_u32(lp + b).value());
                } else {
                    // NMMOUSE.dwItemSpec (DWORD_PTR; -1 is all ones).
                    const u64 v = ptr(lp + b);
                    s.spec = x64() ? static_cast<i64>(v) : static_cast<i64>(static_cast<i32>(v));
                }
            }
            seen.push_back(s);
            if (msg == WM_NOTIFY && s.code == veto_code) return veto_value;
            if (msg == WM_NOTIFY && s.code == NM_CUSTOMDRAW) return s.stage == 1 ? prepaint_ret : item_ret;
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
    u64 ptr(GuestAddr at) { return x64() ? memory.read_u64(at).value() : memory.read_u32(at).value(); }

    HWND make_toolbar(u32 style = kStyle) {
        WindowData d;
        d.class_name = L"ToolbarWindow32";
        d.style = style;
        d.parent = parent;
        d.ctrl_id = 55;
        d.visible = true;
        d.rect = {0, 0, 400, 30};
        d.client_rect = {0, 0, 400, 30};
        const HWND h = hwnd_mgr.create(d);
        (void)send(h, TB_BUTTONSTRUCTSIZE, x64() ? 32 : 20, 0);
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
    i64 sendi(HWND hwnd, u32 msg, u64 wp, u64 lp) {
        const u64 r = send(hwnd, msg, wp, lp);
        return x64() ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    }

    struct Button { u32 command; u8 style; u8 state = TBSTATE_ENABLED; u64 data = 0; };
    void add(HWND h, const std::vector<Button>& buttons) {
        const u32 stride = x64() ? 32 : 20;
        for (usize i = 0; i < buttons.size(); ++i) {
            const GuestAddr p = BUTTONS + static_cast<GuestAddr>(i) * stride;
            for (u32 k = 0; k < stride; k += 4) (void)memory.write_u32(p + k, 0);
            (void)memory.write_u32(p, static_cast<u32>(i));
            (void)memory.write_u32(p + 4, buttons[i].command);
            (void)memory.write_u8(p + 8, buttons[i].state);
            (void)memory.write_u8(p + 9, buttons[i].style);
            if (x64()) { (void)memory.write_u64(p + 16, buttons[i].data); (void)memory.write_u64(p + 24, ~0ull); }
            else { (void)memory.write_u32(p + 12, static_cast<u32>(buttons[i].data)); (void)memory.write_u32(p + 16, 0xFFFFFFFFu); }
        }
        ASSERT_EQ(send(h, TB_ADDBUTTONSW, buttons.size(), BUTTONS), 1u);
    }
    struct R { i32 l, t, r, b; };
    R rect_at(GuestAddr p) {
        return {static_cast<i32>(memory.read_u32(p).value()), static_cast<i32>(memory.read_u32(p + 4).value()),
                static_cast<i32>(memory.read_u32(p + 8).value()), static_cast<i32>(memory.read_u32(p + 12).value())};
    }
    R item_rect(HWND h, u32 i) {
        EXPECT_EQ(send(h, TB_GETITEMRECT, i, RECTP), 1u);
        return rect_at(RECTP);
    }
    void click(HWND h, i32 x, i32 y) {
        (void)send(h, WM_LBUTTONDOWN, 1, pt(x, y));
        (void)send(h, WM_LBUTTONUP, 0, pt(x, y));
    }
    /// The parent's WM_NOTIFY codes (no custom draw) and WM_COMMAND as 0x111.
    std::vector<i32> events() {
        std::vector<i32> out;
        for (const auto& s : seen) {
            if (s.hwnd != parent) continue;
            if (s.msg == WM_COMMAND) out.push_back(0x111);
            else if (s.msg == WM_NOTIFY && s.code != NM_CUSTOMDRAW && s.code != -16 /*NM_RELEASEDCAPTURE*/)
                out.push_back(s.code);
        }
        return out;
    }
    std::vector<u64> commands() {
        std::vector<u64> out;
        for (const auto& s : seen) if (s.hwnd == parent && s.msg == WM_COMMAND) out.push_back(s.wp);
        return out;
    }
    /// TBN_DROPDOWN then NM_LDOWN, and no WM_COMMAND. (Whether the release
    /// after a drop-down sends NM_CLICK is PENDING MEASUREMENT.)
    void expect_dropdown_only() {
        const auto e = events();
        ASSERT_GE(e.size(), 2u);
        EXPECT_EQ(e[0], TBN_DROPDOWN);
        EXPECT_EQ(e[1], NM_LDOWN);
        EXPECT_TRUE(commands().empty());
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
    std::vector<Seen> seen;
    i32 veto_code = 0;
    u64 veto_value = 1;
    u64 prepaint_ret = 0, item_ret = 0;
};

INSTANTIATE_TEST_SUITE_P(Bitness, ToolbarControlTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace

TEST_P(ToolbarControlTest, ClickThroughMouseMessagesSendsCommandThenClick) {
    const HWND h = make_toolbar();
    add(h, {{101, 0, TBSTATE_ENABLED, 0x51}, {102, 0}, {103, 0, 0}});
    // comctl_bars_probe tbex_empty: 23x22 buttons laid edge to edge from 0.
    EXPECT_EQ(item_rect(h, 1).l, 23);
    EXPECT_EQ(item_rect(h, 1).r, 46);
    seen.clear();
    click(h, 10, 10);
    EXPECT_EQ(events(), (std::vector<i32>{NM_LDOWN, 0x111, NM_CLICK}));
    EXPECT_EQ(commands(), (std::vector<u64>{101}));
    for (const auto& s : seen) {
        if (s.msg == WM_COMMAND) EXPECT_EQ(s.lp, h);
        if (s.msg == WM_NOTIFY && (s.code == NM_LDOWN || s.code == NM_CLICK)) EXPECT_EQ(s.spec, 101);
    }
    // Released off the button: no command.
    seen.clear();
    (void)send(h, WM_LBUTTONDOWN, 1, pt(30, 10));
    (void)send(h, WM_MOUSEMOVE, 1, pt(200, 10));
    (void)send(h, WM_LBUTTONUP, 0, pt(200, 10));
    EXPECT_TRUE(commands().empty());
    // A disabled button sends no command.
    seen.clear();
    click(h, 50, 10);
    EXPECT_TRUE(commands().empty());
    // NM_LDOWN returning TRUE prevents the control's processing.
    seen.clear();
    veto_code = NM_LDOWN;
    click(h, 30, 10);
    EXPECT_TRUE(commands().empty());
    veto_code = 0;
    // White space: NM_LDOWN carries -1 (Learn NM_LDOWN (toolbar)); no command.
    seen.clear();
    click(h, 300, 10);
    ASSERT_FALSE(events().empty());
    EXPECT_EQ(events().front(), NM_LDOWN);
    EXPECT_EQ(seen.front().spec, -1);
    EXPECT_TRUE(commands().empty());
    // A subclassed toolbar: SendMessage goes to the window procedure first.
    hwnd_mgr.find(h)->wndproc = 0x402000;
    seen.clear();
    (void)send(h, TB_BUTTONCOUNT, 0, 0);
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].hwnd, h);
    EXPECT_EQ(seen[0].msg, TB_BUTTONCOUNT);
}

TEST_P(ToolbarControlTest, CheckAndCheckGroupToggle) {
    const HWND h = make_toolbar();
    add(h, {{201, BTNS_CHECKGROUP}, {202, BTNS_CHECKGROUP}, {203, BTNS_CHECKGROUP}, {204, BTNS_CHECK}});
    click(h, 30, 10);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 202, 0), 1u);
    click(h, 50, 10);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 202, 0), 0u);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 203, 0), 1u);
    click(h, 50, 10);  // a checked group button stays checked
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 203, 0), 1u);
    click(h, 75, 10);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 204, 0), 1u);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 203, 0), 1u);  // not in 204's group
    click(h, 75, 10);
    EXPECT_EQ(send(h, TB_ISBUTTONCHECKED, 204, 0), 0u);
    EXPECT_EQ(commands(), (std::vector<u64>{202, 203, 203, 204, 204}));
}

TEST_P(ToolbarControlTest, CustomDrawStages) {
    const HWND h = make_toolbar();
    add(h, {{301, 0, TBSTATE_ENABLED, 0x77}, {302, BTNS_CHECK}, {303, 0, 0}});
    EXPECT_EQ(send(h, TB_CHECKBUTTON, 302, 1), 1u);
    const u32 dc = gdi.create_compatible_dc(0);
    const u32 bmp = gdi.create_compatible_bitmap(dc, 400, 30);
    (void)gdi.select_object(dc, bmp);
    const auto stages = [&]() {
        std::vector<u32> out;
        for (const auto& s : seen) if (s.msg == WM_NOTIFY && s.code == NM_CUSTOMDRAW) out.push_back(s.stage);
        return out;
    };
    // CDRF_DODEFAULT: CDDS_PREPAINT only.
    seen.clear();
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    EXPECT_EQ(stages(), (std::vector<u32>{0x1}));
    // CDRF_NOTIFYITEMDRAW | CDRF_NOTIFYPOSTPAINT; items CDRF_NOTIFYPOSTPAINT.
    seen.clear();
    prepaint_ret = 0x30;
    item_ret = 0x10;
    (void)send(h, WM_PAINT, dc, 0);
    EXPECT_EQ(stages(), (std::vector<u32>{0x1, 0x10001, 0x10002, 0x10001, 0x10002, 0x10001, 0x10002, 0x2}));
    std::vector<i64> specs;
    std::vector<u32> states;
    for (const auto& s : seen)
        if (s.code == NM_CUSTOMDRAW && s.stage == 0x10001) { specs.push_back(s.spec); states.push_back(s.item_state); }
    EXPECT_EQ(specs, (std::vector<i64>{301, 302, 303}));
    EXPECT_EQ(states[1] & CDIS_CHECKED, CDIS_CHECKED);
    EXPECT_EQ(states[2] & CDIS_DISABLED, CDIS_DISABLED);
    for (const auto& s : seen)
        if (s.code == NM_CUSTOMDRAW && s.stage == 0x10001 && s.spec == 301) EXPECT_EQ(s.item_lparam, 0x77u);
    // CDRF_NOTIFYITEMDRAW without item post-paint: no CDDS_ITEMPOSTPAINT.
    seen.clear();
    prepaint_ret = 0x20;
    item_ret = 0x4;  // CDRF_SKIPDEFAULT
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    EXPECT_EQ(stages(), (std::vector<u32>{0x1, 0x10001, 0x10001, 0x10001}));
}

TEST_P(ToolbarControlTest, DropDownArrowWholeAndTreatPressed) {
    const HWND h = make_toolbar();
    (void)send(h, TB_SETEXTENDEDSTYLE, 0, TBSTYLE_EX_DRAWDDARROWS);
    add(h, {{401, BTNS_DROPDOWN}, {402, BTNS_WHOLEDROPDOWN}, {403, 0}});
    const R b0 = item_rect(h, 0);
    // TB_GETITEMDROPDOWNRECT: nonzero; the arrow is the button's right part.
    EXPECT_NE(send(h, TB_GETITEMDROPDOWNRECT, 0, RECTP), 0u);
    const R a0 = rect_at(RECTP);
    EXPECT_GT(a0.l, b0.l);
    EXPECT_EQ(a0.r, b0.r);
    EXPECT_EQ(a0.t, b0.t);
    EXPECT_EQ(a0.b, b0.b);
    EXPECT_NE(send(h, TB_GETITEMDROPDOWNRECT, 2, RECTP), 0u);  // no BTNS_DROPDOWN: still nonzero
    // The arrow: TBN_DROPDOWN (iItem 401), then NM_LDOWN, no WM_COMMAND.
    seen.clear();
    click(h, (a0.l + a0.r) / 2, 10);
    expect_dropdown_only();
    EXPECT_EQ(seen.front().spec, 401);
    // The main part: a plain button.
    seen.clear();
    click(h, b0.l + 3, 10);
    EXPECT_EQ(events(), (std::vector<i32>{NM_LDOWN, 0x111, NM_CLICK}));
    EXPECT_EQ(commands(), (std::vector<u64>{401}));
    // BTNS_WHOLEDROPDOWN: anywhere on the button.
    const R b1 = item_rect(h, 1);
    seen.clear();
    click(h, b1.l + 3, 10);
    expect_dropdown_only();
    // TBDDRET_TREATPRESSED: handled, then treated like a regular button.
    seen.clear();
    veto_code = TBN_DROPDOWN;
    veto_value = TBDDRET_TREATPRESSED;
    click(h, b1.l + 3, 10);
    EXPECT_EQ(events(), (std::vector<i32>{TBN_DROPDOWN, NM_LDOWN, 0x111, NM_CLICK}));
    EXPECT_EQ(commands(), (std::vector<u64>{402}));
    veto_code = 0;
    veto_value = 1;
    // Without TBSTYLE_EX_DRAWDDARROWS a BTNS_DROPDOWN button drops down from anywhere.
    const HWND h2 = make_toolbar();
    add(h2, {{501, BTNS_DROPDOWN}});
    seen.clear();
    click(h2, 5, 10);
    expect_dropdown_only();
}

TEST_P(ToolbarControlTest, HotItemChangeFlagsAndVeto) {
    const HWND h = make_toolbar();
    add(h, {{601, 0}, {602, 0}, {603, 0}});
    const auto hot_events = [&]() {
        std::vector<Seen> out;
        for (const auto& s : seen) if (s.msg == WM_NOTIFY && s.code == TBN_HOTITEMCHANGE) out.push_back(s);
        return out;
    };
    EXPECT_EQ(sendi(h, TB_GETHOTITEM, 0, 0), -1);
    seen.clear();
    (void)send(h, WM_MOUSEMOVE, 0, pt(5, 5));
    auto ev = hot_events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].id_new, 601);
    EXPECT_EQ(ev[0].hot_flags, HICF_MOUSE | HICF_ENTERING);
    EXPECT_EQ(sendi(h, TB_GETHOTITEM, 0, 0), 0);
    seen.clear();
    (void)send(h, WM_MOUSEMOVE, 0, pt(30, 5));
    ev = hot_events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].id_old, 601);
    EXPECT_EQ(ev[0].id_new, 602);
    EXPECT_EQ(ev[0].hot_flags, HICF_MOUSE);
    // A nonzero return keeps the item from becoming hot.
    veto_code = TBN_HOTITEMCHANGE;
    (void)send(h, WM_MOUSEMOVE, 0, pt(50, 5));
    EXPECT_EQ(sendi(h, TB_GETHOTITEM, 0, 0), 1);
    veto_code = 0;
    // TB_SETHOTITEM: the previous index back, HICF_OTHER (| LEAVING for -1).
    seen.clear();
    EXPECT_EQ(sendi(h, TB_SETHOTITEM, static_cast<u64>(-1), 0), 1);
    ev = hot_events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].id_old, 602);
    EXPECT_EQ(ev[0].hot_flags, HICF_OTHER | HICF_LEAVING);
    EXPECT_EQ(sendi(h, TB_GETHOTITEM, 0, 0), -1);
    // TB_SETHOTITEM2 carries its flags.
    seen.clear();
    EXPECT_EQ(sendi(h, TB_SETHOTITEM2, 2, HICF_ARROWKEYS), -1);
    ev = hot_events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].id_new, 603);
    EXPECT_EQ(ev[0].hot_flags, HICF_ARROWKEYS | HICF_ENTERING);
    // The pointer leaving: no hot item.
    seen.clear();
    (void)send(h, WM_MOUSELEAVE, 0, 0);
    ev = hot_events();
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].hot_flags & HICF_LEAVING, HICF_LEAVING);
    EXPECT_EQ(sendi(h, TB_GETHOTITEM, 0, 0), -1);
}

TEST_P(ToolbarControlTest, InsertMarkSetGetHitTestAndColor) {
    const HWND h = make_toolbar();
    add(h, {{701, 0}, {702, 0}, {703, 0}});
    (void)memory.write_u32(MARK, 1);
    (void)memory.write_u32(MARK + 4, TBIMHT_AFTER);
    (void)send(h, TB_SETINSERTMARK, 0, MARK);
    (void)memory.write_u32(MARK, 0xCCCCCCCC);
    (void)memory.write_u32(MARK + 4, 0xCCCCCCCC);
    (void)send(h, TB_GETINSERTMARK, 0, MARK);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(MARK).value()), 1);
    EXPECT_EQ(memory.read_u32(MARK + 4).value(), TBIMHT_AFTER);
    // TB_INSERTMARKHITTEST on button 1 (23..46): its left half before it,
    // its right half after it; nonzero on a button.
    const auto hit = [&](i32 x, i32 y) {
        (void)memory.write_u32(PT, static_cast<u32>(x));
        (void)memory.write_u32(PT + 4, static_cast<u32>(y));
        const u64 r = send(h, TB_INSERTMARKHITTEST, PT, MARK);
        return std::make_tuple(r != 0, static_cast<i32>(memory.read_u32(MARK).value()), memory.read_u32(MARK + 4).value());
    };
    EXPECT_EQ(hit(25, 10), std::make_tuple(true, 1, 0u));
    EXPECT_EQ(hit(44, 10), std::make_tuple(true, 1, TBIMHT_AFTER));
    // -1 removes the mark.
    (void)memory.write_u32(MARK, static_cast<u32>(-1));
    (void)memory.write_u32(MARK + 4, 0);
    (void)send(h, TB_SETINSERTMARK, 0, MARK);
    (void)send(h, TB_GETINSERTMARK, 0, MARK);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(MARK).value()), -1);
    // The colour: SET returns the previous one.
    const u64 before = send(h, TB_GETINSERTMARKCOLOR, 0, 0);
    EXPECT_EQ(send(h, TB_SETINSERTMARKCOLOR, 0, 0x0000FF), before);
    EXPECT_EQ(send(h, TB_GETINSERTMARKCOLOR, 0, 0), 0x0000FFu);
}
