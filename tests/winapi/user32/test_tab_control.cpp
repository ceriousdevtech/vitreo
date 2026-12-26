// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_tab_control.cpp
/// @brief SysTabControl32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values come from tools/oracle_probe/tab_control_probe.c
/// (tests/oracle_data/tab_control_probe{32,64}.expected): failure values,
/// TCM_GETITEM's output on a bad index, TCM_SETITEMEXTRA, the notification
/// order of clicks / keys / TCM_SETCURFOCUS, WM_PRINT's messages, and the
/// owner-drawn WM_DRAWITEM fields and classic frame pixels. Geometry that
/// depends on the host font is checked as the probe's relations.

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
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {

constexpr u32 TCM_GETITEMCOUNT = 0x1304, TCM_DELETEITEM = 0x1308, TCM_DELETEALLITEMS = 0x1309,
              TCM_GETITEMRECT = 0x130A, TCM_GETCURSEL = 0x130B, TCM_SETCURSEL = 0x130C,
              TCM_HITTEST = 0x130D, TCM_SETITEMEXTRA = 0x130E, TCM_ADJUSTRECT = 0x1328,
              TCM_SETITEMSIZE = 0x1329, TCM_REMOVEIMAGE = 0x132A, TCM_SETPADDING = 0x132B,
              TCM_GETROWCOUNT = 0x132C, TCM_GETTOOLTIPS = 0x132D, TCM_GETCURFOCUS = 0x132F,
              TCM_SETCURFOCUS = 0x1330, TCM_SETMINTABWIDTH = 0x1331, TCM_HIGHLIGHTITEM = 0x1333,
              TCM_SETEXTENDEDSTYLE = 0x1334, TCM_GETEXTENDEDSTYLE = 0x1335, TCM_GETITEMW = 0x133C,
              TCM_SETITEMW = 0x133D, TCM_INSERTITEMW = 0x133E, CCM_GETUNICODEFORMAT = 0x2006;
constexpr u32 TCIF_TEXT = 1, TCIF_IMAGE = 2, TCIF_PARAM = 8, TCIF_STATE = 0x10;
constexpr u32 WM_NOTIFY = 0x4E, WM_DRAWITEM = 0x2B, WM_ERASEBKGND = 0x14, WM_PRINT = 0x317,
              WM_PRINTCLIENT = 0x318, WM_GETDLGCODE = 0x87, WM_KEYDOWN = 0x100,
              WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_RBUTTONUP = 0x205;
constexpr i32 TCN_KEYDOWN = -550, TCN_SELCHANGE = -551, TCN_SELCHANGING = -552, TCN_FOCUSCHANGE = -554,
              NM_CLICK = -2, NM_RCLICK = -5;
constexpr u32 WS_CHILD_VISIBLE = 0x50000000, TCS_BOTTOM = 0x2, TCS_BUTTONS = 0x100, TCS_MULTILINE = 0x200,
              TCS_FIXEDWIDTH = 0x400, TCS_OWNERDRAWFIXED = 0x2000;
constexpr u32 TCM_INSERTITEMA = 0x1307, TCM_GETITEMA = 0x1305;
constexpr u64 kParentProc = 0x401000, kSubclassProc = 0x402000;

struct Seen {
    HWND hwnd;
    u32 msg;
    i32 code;      ///< NMHDR.code for WM_NOTIFY
    u64 wparam, lparam;
};

class TabControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr ITEM = DATA, BUF = DATA + 0x100, TEXT = DATA + 0x400, RECTP = DATA + 0x600;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64 wp, u64 lp, u64 proc) -> u64 {
            if (proc == kSubclassProc) {
                subclass_seen.push_back(msg);
                return 0x5A5A;
            }
            i32 code = 0;
            if (msg == WM_NOTIFY) code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
            seen.push_back({h, msg, code, wp, lp});
            if (msg == WM_DRAWITEM) draws.push_back(read_draw(lp));
            if (msg == WM_NOTIFY && code == TCN_KEYDOWN) {
                const u32 nm = x64() ? 24 : 12;
                keydowns.emplace_back(memory.read_u16(lp + nm).value(), memory.read_u32(lp + nm + 4).value());
            }
            if (msg == WM_NOTIFY && code == TCN_SELCHANGING) return block_changing ? 1 : 0;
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

    HWND make_tab(u32 style, i32 width = 400, u64 wndproc = 0) {
        WindowData d;
        d.wndproc = wndproc;
        d.class_name = L"SysTabControl32";
        d.style = WS_CHILD_VISIBLE | style;
        d.parent = parent;
        d.ctrl_id = 77;
        d.visible = true;
        d.rect = {0, 0, width, 200};
        d.client_rect = {0, 0, width, 200};
        return hwnd_mgr.create(d);
    }

    u64 send(HWND hwnd, u32 msg, u64 wp, u64 lp, bool ansi = false) {
        const u64 args[4] = {hwnd, msg, wp, lp};
        for (usize i = 0; i < 4; ++i) {
            if (x64()) {
                u64* gp[4] = {&cpu.gpr.rcx, &cpu.gpr.rdx, &cpu.gpr.r8, &cpu.gpr.r9};
                *gp[i] = args[i];
            } else {
                EXPECT_TRUE(memory.write_u32(cpu.gpr.rsp + 4 + i * 4, static_cast<u32>(args[i])).is_ok());
            }
        }
        if (ansi) impl_SendMessageA(marshaler, msm);
        else impl_SendMessageW(marshaler, msm);
        return x64() ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFF);
    }
    i64 sendi(HWND hwnd, u32 msg, u64 wp, u64 lp, bool ansi = false) {
        const u64 r = send(hwnd, msg, wp, lp, ansi);
        return x64() ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    }

    u32 off_text() const { return x64() ? 16 : 12; }
    u32 off_cch() const { return x64() ? 24 : 16; }
    u32 off_image() const { return x64() ? 28 : 20; }
    u32 off_lparam() const { return x64() ? 32 : 24; }

    void write_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    u64 read_ptr(GuestAddr at) {
        return x64() ? memory.read_u64(at).value() : memory.read_u32(at).value();
    }
    void write_text(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
    }

    i64 insert(HWND tab, i32 at, const std::u16string& text, u64 lparam = 0, u32 mask = TCIF_TEXT | TCIF_PARAM) {
        for (u32 i = 0; i < 48; i += 4) (void)memory.write_u32(ITEM + i, 0);
        (void)memory.write_u32(ITEM, mask);
        write_text(TEXT, text);
        write_ptr(ITEM + off_text(), TEXT);
        write_ptr(ITEM + off_lparam(), lparam);
        return sendi(tab, TCM_INSERTITEMW, static_cast<u64>(static_cast<i64>(at)), ITEM);
    }

    Rect item_rect(HWND tab, i32 i) {
        (void)send(tab, TCM_GETITEMRECT, static_cast<u64>(i), RECTP);
        return {static_cast<i32>(memory.read_u32(RECTP).value()), static_cast<i32>(memory.read_u32(RECTP + 4).value()),
                static_cast<i32>(memory.read_u32(RECTP + 8).value()), static_cast<i32>(memory.read_u32(RECTP + 12).value())};
    }

    std::vector<i32> codes() {
        std::vector<i32> out;
        for (const auto& s : seen) if (s.msg == WM_NOTIFY && s.hwnd == parent) out.push_back(s.code);
        seen.clear();
        return out;
    }

    struct Draw { u32 type, id, item, action, state; Rect rc; u64 data; u64 hwnd; };
    Draw read_draw(GuestAddr p) {
        Draw d{};
        d.type = memory.read_u32(p).value();
        d.id = memory.read_u32(p + 4).value();
        d.item = memory.read_u32(p + 8).value();
        d.action = memory.read_u32(p + 12).value();
        d.state = memory.read_u32(p + 16).value();
        const u32 rc = x64() ? 40 : 28;
        d.rc = {static_cast<i32>(memory.read_u32(p + rc).value()), static_cast<i32>(memory.read_u32(p + rc + 4).value()),
                static_cast<i32>(memory.read_u32(p + rc + 8).value()), static_cast<i32>(memory.read_u32(p + rc + 12).value())};
        d.data = x64() ? memory.read_u64(p + 56).value() : memory.read_u32(p + 44).value();
        d.hwnd = x64() ? memory.read_u64(p + 24).value() : memory.read_u32(p + 20).value();
        return d;
    }

    void click(HWND tab, i32 item, bool right = false) {
        const Rect r = item_rect(tab, item);
        const u64 pt = (static_cast<u64>((r.top + r.bottom) / 2) << 16) | static_cast<u16>((r.left + r.right) / 2);
        if (!right) (void)send(tab, WM_LBUTTONDOWN, 1, pt);
        (void)send(tab, right ? WM_RBUTTONUP : WM_LBUTTONUP, 0, pt);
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
    HWND parent = 0;
    std::vector<Seen> seen;
    std::vector<Draw> draws;
    std::vector<std::pair<u32, u32>> keydowns;
    bool block_changing = false;
    std::vector<u32> subclass_seen;

    Rect adjust(HWND tab, bool larger, Rect r) {
        (void)memory.write_u32(RECTP, static_cast<u32>(r.left)); (void)memory.write_u32(RECTP + 4, static_cast<u32>(r.top));
        (void)memory.write_u32(RECTP + 8, static_cast<u32>(r.right)); (void)memory.write_u32(RECTP + 12, static_cast<u32>(r.bottom));
        (void)send(tab, TCM_ADJUSTRECT, larger ? 1 : 0, RECTP);
        return {static_cast<i32>(memory.read_u32(RECTP).value()), static_cast<i32>(memory.read_u32(RECTP + 4).value()),
                static_cast<i32>(memory.read_u32(RECTP + 8).value()), static_cast<i32>(memory.read_u32(RECTP + 12).value())};
    }
    i64 hit(HWND tab, i32 x, i32 y, u32* flags = nullptr) {
        (void)memory.write_u32(BUF, static_cast<u32>(x));
        (void)memory.write_u32(BUF + 4, static_cast<u32>(y));
        const i64 r = sendi(tab, TCM_HITTEST, 0, BUF);
        if (flags) *flags = memory.read_u32(BUF + 8).value();
        return r;
    }
};

TEST_P(TabControlTest, EmptyControlFailureValues) {
    // tab_control_probe "empty *".
    const HWND tab = make_tab(0);
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), -1);
    EXPECT_EQ(sendi(tab, TCM_GETCURFOCUS, 0, 0), -1);
    EXPECT_EQ(sendi(tab, TCM_GETITEMCOUNT, 0, 0), 0);
    EXPECT_EQ(sendi(tab, TCM_GETROWCOUNT, 0, 0), 0);
    EXPECT_EQ(sendi(tab, TCM_DELETEITEM, 0, 0), 0);
    EXPECT_EQ(sendi(tab, TCM_DELETEALLITEMS, 0, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 0, 0), -1);
    for (u32 i = 0; i < 16; i += 4) (void)memory.write_u32(RECTP + i, 9);
    EXPECT_EQ(sendi(tab, TCM_GETITEMRECT, 0, RECTP), 0);
    // "rect=0,0,0,19": written anyway, as an empty tab of the row height.
    EXPECT_EQ(memory.read_u32(RECTP).value(), 0u);
    EXPECT_EQ(memory.read_u32(RECTP + 4).value(), 0u);
    EXPECT_EQ(memory.read_u32(RECTP + 8).value(), 0u);
    EXPECT_GT(memory.read_u32(RECTP + 12).value(), 0u);
    EXPECT_EQ(sendi(tab, CCM_GETUNICODEFORMAT, 0, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_GETEXTENDEDSTYLE, 0, 0), 0);
    const i64 default_min = sendi(tab, TCM_SETMINTABWIDTH, 0, 50);
    EXPECT_GT(default_min, 0);  // the computed default ("ret=0000002a" for Tahoma 8)
    EXPECT_EQ(sendi(tab, TCM_SETMINTABWIDTH, 0, static_cast<u64>(-1)), 50);
    EXPECT_EQ(sendi(tab, TCM_SETITEMSIZE, 0, (22u << 16) | 60u), 0x60);      // "ret=00000060"
    EXPECT_EQ(sendi(tab, TCM_SETITEMSIZE, 0, 0), 0x16003c);                 // "ret=0016003c"
    EXPECT_EQ(sendi(tab, TCM_GETTOOLTIPS, 0, 0), 0);
    EXPECT_EQ(sendi(tab, WM_GETDLGCODE, 0, 0), 0x81);
}

TEST_P(TabControlTest, ItemsSelectionAndGetItem) {
    const HWND tab = make_tab(0);
    EXPECT_EQ(insert(tab, 0, u"z"), 0);
    EXPECT_EQ(insert(tab, 5, u"y"), 1);   // "insert_at_5 ret=00000001"
    EXPECT_EQ(insert(tab, -1, u"x"), -1);  // "insert_at_neg ret=ffffffff"
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 0);  // the first insertion selects
    EXPECT_EQ(sendi(tab, TCM_SETITEMEXTRA, 4, 0), 0);  // only while empty

    // A bad index: TCIF_TEXT clears pszText; else TCIF_IMAGE clears iImage.
    (void)memory.write_u32(ITEM, TCIF_TEXT | TCIF_IMAGE | TCIF_STATE);
    write_ptr(ITEM + off_text(), BUF);
    (void)memory.write_u32(ITEM + off_cch(), 8);
    (void)memory.write_u32(ITEM + off_image(), 77);
    (void)memory.write_u32(ITEM + 4, 0x55);
    (void)memory.write_u32(ITEM + 8, 0xFFFFFFFF);
    EXPECT_EQ(sendi(tab, TCM_GETITEMW, 9, ITEM), 0);
    EXPECT_EQ(read_ptr(ITEM + off_text()), 0u);
    EXPECT_EQ(memory.read_u32(ITEM + off_image()).value(), 77u);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 0x55u);
    write_ptr(ITEM + off_text(), BUF);
    (void)memory.write_u32(ITEM, TCIF_IMAGE | TCIF_STATE);
    EXPECT_EQ(sendi(tab, TCM_GETITEMW, 9, ITEM), 0);
    EXPECT_EQ(read_ptr(ITEM + off_text()), BUF);
    EXPECT_EQ(memory.read_u32(ITEM + off_image()).value(), 0u);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 0x55u);

    (void)memory.write_u32(ITEM, TCIF_TEXT | TCIF_IMAGE | TCIF_STATE);
    (void)memory.write_u32(ITEM + off_image(), 77);
    EXPECT_EQ(sendi(tab, TCM_GETITEMW, 0, ITEM), 1);
    EXPECT_EQ(memory.read_u16(BUF).value(), u'z');
    EXPECT_EQ(memory.read_u16(BUF + 2).value(), 0u);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(ITEM + off_image()).value()), -1);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 1u);  // selected: TCIS_BUTTONPRESSED
    (void)memory.write_u32(ITEM + off_cch(), 1);
    (void)memory.write_u16(BUF, u'Q');
    EXPECT_EQ(sendi(tab, TCM_GETITEMW, 0, ITEM), 1);
    EXPECT_EQ(memory.read_u16(BUF).value(), 0u);  // "getitem0_cch1 first=0"

    EXPECT_EQ(sendi(tab, TCM_HIGHLIGHTITEM, 0, 1), 1);
    (void)memory.write_u32(ITEM, TCIF_STATE);
    (void)memory.write_u32(ITEM + 8, 3);
    (void)sendi(tab, TCM_GETITEMW, 0, ITEM);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 3u);  // "hilite0 state=00000003"
    EXPECT_EQ(sendi(tab, TCM_HIGHLIGHTITEM, 9, 1), 0);

    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 9, 0), -1);
    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 1, 0), 0);
    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 1, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_DELETEITEM, 1, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), -1);  // the selection was deleted
    EXPECT_EQ(sendi(tab, TCM_DELETEALLITEMS, 0, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_SETEXTENDEDSTYLE, 0, 3), 0);
    EXPECT_EQ(sendi(tab, TCM_SETEXTENDEDSTYLE, 1, 0), 3);
    EXPECT_EQ(sendi(tab, TCM_GETEXTENDEDSTYLE, 0, 0), 2);
    EXPECT_TRUE(codes().empty());  // TCM_SETCURSEL notifies nobody
}

TEST_P(TabControlTest, ItemExtraBytes) {
    const HWND tab = make_tab(0);
    EXPECT_EQ(sendi(tab, TCM_SETITEMEXTRA, 8, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_SETITEMEXTRA, static_cast<u64>(-1), 0), 0);
    for (u32 i = 0; i < 64; i += 4) (void)memory.write_u32(ITEM + i, 0);
    (void)memory.write_u32(ITEM, TCIF_TEXT | TCIF_PARAM);
    write_text(TEXT, u"e");
    write_ptr(ITEM + off_text(), TEXT);
    for (u32 i = 0; i < 8; ++i) (void)memory.write_u8(ITEM + off_lparam() + i, static_cast<u8>(0xA0 + i));
    EXPECT_EQ(sendi(tab, TCM_INSERTITEMW, 0, ITEM), 0);
    for (u32 i = 0; i < 64; ++i) (void)memory.write_u8(BUF + i, 0xEE);
    (void)memory.write_u32(BUF, TCIF_PARAM);
    EXPECT_EQ(sendi(tab, TCM_GETITEMW, 0, BUF), 1);
    for (u32 i = 0; i < 8; ++i) EXPECT_EQ(memory.read_u8(BUF + off_lparam() + i).value(), 0xA0 + i);  // "bytes=a0a1..a7"
}

TEST_P(TabControlTest, GeometryRelations) {
    const HWND tab = make_tab(0);
    ASSERT_EQ(insert(tab, 0, u"a"), 0);
    ASSERT_EQ(insert(tab, 1, u"hello world"), 1);
    ASSERT_EQ(insert(tab, 2, u"Wx"), 2);
    const Rect r0 = item_rect(tab, 0), r1 = item_rect(tab, 1), r2 = item_rect(tab, 2);
    EXPECT_EQ(r0.left, 2);  // "default item0 left=2 top=2"
    EXPECT_EQ(r0.top, 2);
    EXPECT_EQ(r1.left, r0.right);
    EXPECT_EQ(r2.left, r1.right);
    EXPECT_EQ(r1.bottom - r1.top, r0.bottom - r0.top);
    EXPECT_EQ(sendi(tab, TCM_GETROWCOUNT, 0, 0), 1);
    // TCM_ADJUSTRECT(FALSE) "adjust_false=4,23,-4,-4" with a 19-high row.
    for (i32 v : {0, 0, 400, 200}) (void)v;
    (void)memory.write_u32(RECTP, 0); (void)memory.write_u32(RECTP + 4, 0);
    (void)memory.write_u32(RECTP + 8, 400); (void)memory.write_u32(RECTP + 12, 200);
    (void)send(tab, TCM_ADJUSTRECT, 0, RECTP);
    EXPECT_EQ(memory.read_u32(RECTP).value(), 4u);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(RECTP + 4).value()), (r0.bottom - r0.top) + 4);
    EXPECT_EQ(memory.read_u32(RECTP + 8).value(), 396u);
    EXPECT_EQ(memory.read_u32(RECTP + 12).value(), 196u);
    (void)send(tab, TCM_ADJUSTRECT, 1, RECTP);
    EXPECT_EQ(memory.read_u32(RECTP).value(), 0u);
    EXPECT_EQ(memory.read_u32(RECTP + 4).value(), 0u);
    EXPECT_EQ(memory.read_u32(RECTP + 8).value(), 400u);
    EXPECT_EQ(memory.read_u32(RECTP + 12).value(), 200u);
    // TCM_HITTEST: "flags=06" on a tab, -1 / "flags=01" off the row.
    (void)memory.write_u32(BUF, static_cast<u32>((r1.left + r1.right) / 2));
    (void)memory.write_u32(BUF + 4, static_cast<u32>((r1.top + r1.bottom) / 2));
    EXPECT_EQ(sendi(tab, TCM_HITTEST, 0, BUF), 1);
    EXPECT_EQ(memory.read_u32(BUF + 8).value(), 6u);
    (void)memory.write_u32(BUF, 200); (void)memory.write_u32(BUF + 4, 150);
    EXPECT_EQ(sendi(tab, TCM_HITTEST, 0, BUF), -1);
    EXPECT_EQ(memory.read_u32(BUF + 8).value(), 1u);
    // TCM_SETITEMSIZE's height applies at once ("itemsize90x30 h=30").
    (void)send(tab, TCM_SETITEMSIZE, 0, (30u << 16) | 90u);
    EXPECT_EQ(item_rect(tab, 0).bottom - item_rect(tab, 0).top, 30);
    // TCS_BUTTONS rows start at y 0 and keep 3 pixels between buttons.
    const HWND buttons = make_tab(TCS_BUTTONS);
    ASSERT_EQ(insert(buttons, 0, u"a"), 0);
    ASSERT_EQ(insert(buttons, 1, u"b"), 1);
    EXPECT_EQ(item_rect(buttons, 0).top, 0);
    EXPECT_EQ(item_rect(buttons, 1).left, item_rect(buttons, 0).right + 3);
    // TCM_REMOVEIMAGE: "removeimage0 item1_image=0", then -1.
    (void)memory.write_u32(ITEM, TCIF_IMAGE);
    (void)memory.write_u32(ITEM + off_image(), 1);
    EXPECT_EQ(sendi(tab, TCM_SETITEMW, 1, ITEM), 1);
    (void)send(tab, TCM_REMOVEIMAGE, 0, 0);
    (void)memory.write_u32(ITEM, TCIF_IMAGE);
    (void)send(tab, TCM_GETITEMW, 1, ITEM);
    EXPECT_EQ(memory.read_u32(ITEM + off_image()).value(), 0u);
    (void)send(tab, TCM_REMOVEIMAGE, 0, 0);
    (void)send(tab, TCM_GETITEMW, 1, ITEM);
    EXPECT_EQ(static_cast<i32>(memory.read_u32(ITEM + off_image()).value()), -1);
}

TEST_P(TabControlTest, MouseKeyAndFocusNotifications) {
    const HWND tab = make_tab(0);
    for (const char16_t* t : {u"a", u"hello world", u"Wx"}) (void)insert(tab, 9, t);
    (void)codes();
    click(tab, 1);  // "lclick1": SELCHANGING, SELCHANGE on down, NM_CLICK on up
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_SELCHANGING, TCN_SELCHANGE, NM_CLICK}));
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_GETCURFOCUS, 0, 0), 1);
    click(tab, 1);  // the selected tab: NM_CLICK only
    EXPECT_EQ(codes(), (std::vector<i32>{NM_CLICK}));
    block_changing = true;
    click(tab, 2);  // TCN_SELCHANGING returning TRUE keeps the selection
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_SELCHANGING, NM_CLICK}));
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 1);
    block_changing = false;
    click(tab, 2, true);
    EXPECT_EQ(codes(), (std::vector<i32>{NM_RCLICK}));
    (void)send(tab, WM_KEYDOWN, 0x27, 0x014d0001);
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 2);
    {
        // NMTCKEYDOWN, read while the notification is delivered.
        ASSERT_FALSE(keydowns.empty());
        EXPECT_EQ(keydowns[0].first, 0x27u);
        EXPECT_EQ(keydowns[0].second, 0x14du);  // HIWORD(lParam)
    }
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_KEYDOWN, TCN_SELCHANGING, TCN_SELCHANGE}));
    (void)send(tab, WM_KEYDOWN, 'A', 0x001e0001);
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_KEYDOWN}));
    (void)send(tab, TCM_SETCURFOCUS, 0, 0);
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_SELCHANGING, TCN_SELCHANGE}));
    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 2, 0), 0);
    EXPECT_TRUE(codes().empty());

    const HWND buttons = make_tab(TCS_BUTTONS);
    for (const char16_t* t : {u"a", u"b", u"c"}) (void)insert(buttons, 9, t);
    (void)codes();
    (void)send(buttons, TCM_SETCURFOCUS, 2, 0);  // "buttons setcurfocus2"
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_FOCUSCHANGE}));
    EXPECT_EQ(sendi(buttons, TCM_GETCURSEL, 0, 0), 0);
    EXPECT_EQ(sendi(buttons, TCM_GETCURFOCUS, 0, 0), 2);
}

TEST_P(TabControlTest, OwnerDrawnPrintSendsDrawItemAndPaintsTheClassicFrame) {
    const HWND tab = make_tab(TCS_OWNERDRAWFIXED);
    (void)send(tab, TCM_SETITEMSIZE, 0, (22u << 16) | 60u);
    for (i32 i = 0; i < 3; ++i) (void)insert(tab, i, i == 1 ? u"hello world" : u"a", 0x1000 + static_cast<u64>(i));
    (void)send(tab, TCM_SETCURSEL, 1, 0);
    const Rect r0 = item_rect(tab, 0), r1 = item_rect(tab, 1), r2 = item_rect(tab, 2);
    ASSERT_EQ(r0.bottom - r0.top, 22);

    // WM_PRINT(PRF_CLIENT | PRF_ERASEBKGND): WM_ERASEBKGND then WM_PRINTCLIENT
    // to the control itself ("owner_print_c_e"); PRF_ERASEBKGND alone sends nothing.
    seen.clear();
    EXPECT_EQ(sendi(tab, WM_PRINT, 0x1234, 0xC), 1);
    std::vector<u32> self;
    for (const auto& s : seen) if (s.hwnd == tab) self.push_back(s.msg);
    EXPECT_EQ(self, (std::vector<u32>{WM_ERASEBKGND, WM_PRINTCLIENT}));
    seen.clear();
    EXPECT_EQ(sendi(tab, WM_PRINT, 0x1234, 0x8), 1);
    EXPECT_TRUE(seen.empty());

    const Handle screen = gdi.get_dc(0);
    const Handle dc = gdi.create_compatible_dc(screen);
    const Handle bmp = gdi.create_compatible_bitmap(screen, 400, 200);  // 32 bpp, not the memory DC's 1 bpp
    (void)gdi.select_object(dc, bmp);
    (void)gdi.fill_rect_gdi(dc, 0, 0, 400, 200, 0x563412);
    draws.clear();
    EXPECT_EQ(sendi(tab, WM_PRINTCLIENT, dc, 4), 0);
    ASSERT_EQ(draws.size(), 3u);
    // Unselected first in index order, the selection last.
    EXPECT_EQ(draws[0].item, 0u);
    EXPECT_EQ(draws[1].item, 2u);
    EXPECT_EQ(draws[2].item, 1u);
    for (const auto& d : draws) {
        EXPECT_EQ(d.type, 101u);
        EXPECT_EQ(d.id, 77u);
        EXPECT_EQ(d.action, 1u);
        EXPECT_EQ(d.hwnd, tab);
        EXPECT_EQ(d.data, 0x1000u + d.item);
    }
    EXPECT_EQ(draws[0].state, 0u);
    EXPECT_EQ(draws[2].state, 1u);
    // rcItem: unselected inset (2,0,2,2) "rc=4,2,42,22"; selected inflated by 2 "rc=42,0,117,26".
    EXPECT_EQ(draws[0].rc.left, r0.left + 2);
    EXPECT_EQ(draws[0].rc.top, r0.top);
    EXPECT_EQ(draws[0].rc.right, r0.right - 2);
    EXPECT_EQ(draws[0].rc.bottom, r0.bottom - 2);
    EXPECT_EQ(draws[1].rc.left, r2.left + 2);
    EXPECT_EQ(draws[2].rc.left, r1.left - 2);
    EXPECT_EQ(draws[2].rc.top, r1.top - 2);
    EXPECT_EQ(draws[2].rc.right, r1.right + 2);
    EXPECT_EQ(draws[2].rc.bottom, r1.bottom + 2);

    // owner_map: the display area's raised border, the selected tab's frame,
    // and nothing inside the tabs or the display area.
    EXPECT_EQ(gdi.get_pixel(dc, 0, 150), 0xFFFFFFu);
    EXPECT_EQ(gdi.get_pixel(dc, 1, 150), 0xE3E3E3u);
    EXPECT_EQ(gdi.get_pixel(dc, 398, 150), 0xA0A0A0u);
    EXPECT_EQ(gdi.get_pixel(dc, 399, 150), 0x696969u);
    EXPECT_EQ(gdi.get_pixel(dc, 200, 199), 0x696969u);
    EXPECT_EQ(gdi.get_pixel(dc, 200, 198), 0xA0A0A0u);
    EXPECT_EQ(gdi.get_pixel(dc, 200, 150), 0x563412u);
    EXPECT_EQ(gdi.get_pixel(dc, 300, 24), 0xFFFFFFu);
    EXPECT_EQ(gdi.get_pixel(dc, 300, 25), 0xE3E3E3u);
    EXPECT_EQ(gdi.get_pixel(dc, r1.left - 2, 0), 0xF0F0F0u);    // rounded corner ("y=0: ... f0f0f0x2 ffffffx71")
    EXPECT_EQ(gdi.get_pixel(dc, r1.left, 0), 0xFFFFFFu);        // top edge
    EXPECT_EQ(gdi.get_pixel(dc, r1.left + 2, 1), 0xE3E3E3u);
    EXPECT_EQ(gdi.get_pixel(dc, r1.left - 2, 10), 0xFFFFFFu);   // left edges
    EXPECT_EQ(gdi.get_pixel(dc, r1.left - 1, 10), 0xE3E3E3u);
    EXPECT_EQ(gdi.get_pixel(dc, r1.right, 10), 0xA0A0A0u);      // right edges
    EXPECT_EQ(gdi.get_pixel(dc, r1.right + 1, 10), 0x696969u);
    EXPECT_EQ(gdi.get_pixel(dc, r1.right + 1, 2), 0xFFFFFFu);
    EXPECT_EQ(gdi.get_pixel(dc, (r1.left + r1.right) / 2, 10), 0x563412u);
    EXPECT_EQ(gdi.get_pixel(dc, (r0.left + r0.right) / 2, 10), 0x563412u);
    EXPECT_EQ(gdi.get_pixel(dc, 395, 5), 0x563412u);

    // WM_ERASEBKGND fills with the class brush (COLOR_BTNFACE) and returns 1.
    EXPECT_EQ(sendi(tab, WM_ERASEBKGND, dc, 0), 1);
    EXPECT_EQ(gdi.get_pixel(dc, 200, 150), 0xF0F0F0u);
    (void)gdi.delete_dc(dc);
}

TEST_P(TabControlTest, MultiLineRowsRowCountAdjustRectAndHitTest) {
    // tab_control_probe "multi120" relations (TCS_MULTILINE, 120 wide): two
    // rows; tab 0 (selected) alone in the row next to the display area,
    // stretched to end 2 pixels from the right; tabs 1 and 2 in the outer
    // row, edge to edge, filling 2..118; TCM_ADJUSTRECT top = 2 rows + 4.
    // Fixed 50-pixel tabs give the probe's row split (two fit, three do not).
    const HWND tab = make_tab(TCS_MULTILINE | TCS_FIXEDWIDTH, 120);
    (void)send(tab, TCM_SETITEMSIZE, 0, (19u << 16) | 50u);
    for (i32 i = 0; i < 3; ++i) ASSERT_EQ(insert(tab, i, u"t"), i);
    EXPECT_EQ(sendi(tab, TCM_GETROWCOUNT, 0, 0), 2);
    const Rect r0 = item_rect(tab, 0), r1 = item_rect(tab, 1), r2 = item_rect(tab, 2);
    const i32 h = r1.bottom - r1.top;
    EXPECT_EQ(h, 19);
    EXPECT_EQ(r1.left, 2); EXPECT_EQ(r1.top, 2);
    EXPECT_EQ(r2.left, r1.right); EXPECT_EQ(r2.top, 2); EXPECT_EQ(r2.right, 118);
    EXPECT_EQ(r0.left, 2); EXPECT_EQ(r0.top, 2 + h); EXPECT_EQ(r0.right, 118); EXPECT_EQ(r0.bottom, 2 + 2 * h);
    const Rect a = adjust(tab, false, {0, 0, 120, 200});
    EXPECT_EQ(a.left, 4); EXPECT_EQ(a.top, 2 * h + 4); EXPECT_EQ(a.right, 116); EXPECT_EQ(a.bottom, 196);
    const Rect b = adjust(tab, true, a);  // "adjust_true_back=0,0,0,0"
    EXPECT_EQ(b.left, 0); EXPECT_EQ(b.top, 0); EXPECT_EQ(b.right, 120); EXPECT_EQ(b.bottom, 200);
    u32 flags = 0;
    EXPECT_EQ(hit(tab, 60, r0.top + 5, &flags), 0);
    EXPECT_EQ(flags, 6u);
    EXPECT_EQ(hit(tab, r2.left + 3, 5, &flags), 2);
    EXPECT_EQ(hit(tab, 60, 150, &flags), -1);
    EXPECT_EQ(flags, 1u);

    // Clicking a tab of the outer row: TCN_SELCHANGING, TCN_SELCHANGE on
    // the button down ("lclick1"), and its row moves next to the display area.
    (void)codes();
    click(tab, 2);
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_SELCHANGING, TCN_SELCHANGE, NM_CLICK}));
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 2);
    EXPECT_EQ(item_rect(tab, 2).top, 2 + h);
    EXPECT_EQ(item_rect(tab, 0).top, 2);
    // A refused TCN_SELCHANGING keeps the selection and the rows.
    block_changing = true;
    click(tab, 0);
    EXPECT_EQ(codes(), (std::vector<i32>{TCN_SELCHANGING, NM_CLICK}));
    EXPECT_EQ(sendi(tab, TCM_GETCURSEL, 0, 0), 2);
    EXPECT_EQ(item_rect(tab, 0).top, 2);
    block_changing = false;
}

TEST_P(TabControlTest, AdjustRectTopAndBottom) {
    // Top tabs: "adjust_false=4,23,-4,-4" for one row of height h: 4 on three
    // sides, h + 4 on the tab side; TRUE is the exact inverse.
    const HWND top = make_tab(0);
    ASSERT_EQ(insert(top, 0, u"a"), 0);
    const i32 h = item_rect(top, 0).bottom - item_rect(top, 0).top;
    Rect a = adjust(top, false, {0, 0, 400, 200});
    EXPECT_EQ(a.left, 4); EXPECT_EQ(a.top, h + 4); EXPECT_EQ(a.right, 396); EXPECT_EQ(a.bottom, 196);
    Rect b = adjust(top, true, a);
    EXPECT_EQ(b.left, 0); EXPECT_EQ(b.top, 0); EXPECT_EQ(b.right, 400); EXPECT_EQ(b.bottom, 200);
    // Bottom tabs (TCS_BOTTOM): the display area must not cover the tab row
    // (Learn TCM_ADJUSTRECT: the display area), and TRUE still inverts FALSE.
    const HWND bottom = make_tab(TCS_BOTTOM);
    ASSERT_EQ(insert(bottom, 0, u"a"), 0);
    const Rect t = item_rect(bottom, 0);
    EXPECT_GT(t.top, 100);  // the row is at the bottom
    a = adjust(bottom, false, {0, 0, 400, 200});
    EXPECT_EQ(a.left, 4); EXPECT_EQ(a.top, 4); EXPECT_EQ(a.right, 396);
    EXPECT_LE(a.bottom, t.top);
    b = adjust(bottom, true, a);
    EXPECT_EQ(b.left, 0); EXPECT_EQ(b.top, 0); EXPECT_EQ(b.right, 400); EXPECT_EQ(b.bottom, 200);
    u32 flags = 0;
    EXPECT_EQ(hit(bottom, (t.left + t.right) / 2, (t.top + t.bottom) / 2, &flags), 0);
    EXPECT_EQ(flags, 6u);
    EXPECT_EQ(hit(bottom, (t.left + t.right) / 2, 10, &flags), -1);
}

TEST_P(TabControlTest, OverflowingRowScrollsTheSelectionIntoView) {
    // "overflow": a row wider than the control scrolls by whole tabs so the
    // selected tab is wholly left of the 36-pixel arrows (364..400).
    const HWND tab = make_tab(TCS_FIXEDWIDTH);
    (void)send(tab, TCM_SETITEMSIZE, 0, (19u << 16) | 71u);
    for (i32 i = 0; i < 12; ++i) ASSERT_EQ(insert(tab, i, u"hello world"), i);
    EXPECT_EQ(item_rect(tab, 11).left, 783);  // "item11_left=783"
    EXPECT_EQ(sendi(tab, TCM_GETROWCOUNT, 0, 0), 1);
    EXPECT_EQ(sendi(tab, TCM_SETCURSEL, 11, 0), 0);
    EXPECT_EQ(item_rect(tab, 11).left, 286);  // "sel11 item11_left=286 item0_left=-495"
    EXPECT_EQ(item_rect(tab, 0).left, -495);
    EXPECT_EQ(hit(tab, 380, 10), -1);         // the arrows cover the row
}

TEST_P(TabControlTest, SubclassedTabControlSeesSendMessageFirst) {
    // SendMessage delivers to the window procedure (a subclass or ATL
    // superclass), not to the class procedure behind it.
    const HWND tab = make_tab(0, 400, kSubclassProc);
    (void)memory.write_u32(ITEM, TCIF_TEXT);
    write_text(TEXT, u"x");
    write_ptr(ITEM + off_text(), TEXT);
    EXPECT_EQ(sendi(tab, TCM_INSERTITEMW, 0, ITEM), 0x5A5A);
    EXPECT_EQ(sendi(tab, TCM_GETITEMCOUNT, 0, 0), 0x5A5A);
    EXPECT_EQ(sendi(tab, TCM_INSERTITEMA, 0, ITEM, /*ansi=*/true) & 0xFFFF, 0x5A5A);
    EXPECT_EQ(subclass_seen, (std::vector<u32>{TCM_INSERTITEMW, TCM_GETITEMCOUNT, TCM_INSERTITEMA}));
}

TEST_P(TabControlTest, AnsiSendMessageReachesTheClassProcedure) {
    const HWND tab = make_tab(0);
    const char* text = "Ansi";
    for (usize i = 0; i <= 4; ++i) (void)memory.write_u8(TEXT + i, static_cast<u8>(text[i]));
    for (u32 i = 0; i < 48; i += 4) (void)memory.write_u32(ITEM + i, 0);
    (void)memory.write_u32(ITEM, TCIF_TEXT);
    write_ptr(ITEM + off_text(), TEXT);
    EXPECT_EQ(sendi(tab, TCM_INSERTITEMA, 0, ITEM, true), 0);
    EXPECT_EQ(sendi(tab, TCM_GETITEMCOUNT, 0, 0, true), 1);
    write_ptr(ITEM + off_text(), BUF);
    (void)memory.write_u32(ITEM + off_cch(), 16);
    EXPECT_EQ(sendi(tab, TCM_GETITEMA, 0, ITEM, true), 1);
    for (usize i = 0; i <= 4; ++i) EXPECT_EQ(memory.read_u8(BUF + i).value(), static_cast<u8>(text[i]));
    EXPECT_TRUE(subclass_seen.empty());
}

INSTANTIATE_TEST_SUITE_P(Bitness, TabControlTest, ::testing::Values(false, true),
                         [](const ::testing::TestParamInfo<bool>& i) {
                             return i.param ? std::string("x64") : std::string("x86");
                         });

}  // namespace
