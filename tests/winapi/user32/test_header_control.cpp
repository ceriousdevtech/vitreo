// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_header_control.cpp
/// @brief SysHeader32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values come from tools/oracle_probe/header_probe.c
/// (tests/oracle_data/header_probe{32,64}.expected): insert clamping and
/// failures, the order array, HDM_GETITEM's per-mask writes and text
/// truncation, HDM_SETITEM's HDN_ITEMCHANGING/CHANGED and veto, item
/// rectangles, HDM_LAYOUT, the hit-test divider zones, the mouse sequences
/// (click, divider track, track veto, drag) and the custom-draw stages.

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
using namespace vitreo::winapi::hdr;

namespace {

constexpr u32 WM_NOTIFY = 0x4E, WM_DRAWITEM = 0x2B, WM_PAINT = 0x0F, WM_PRINTCLIENT = 0x318,
              WM_LBUTTONDOWN = 0x201, WM_LBUTTONUP = 0x202, WM_MOUSEMOVE = 0x200,
              WM_LBUTTONDBLCLK = 0x203, WM_RBUTTONUP = 0x205, WM_CONTEXTMENU = 0x7B;
constexpr u64 kParentProc = 0x401000;

struct Seen {
    HWND hwnd;
    u32 msg;
    i32 code;
    i32 item;
    u32 pitem_mask;
    i32 pitem_cxy;
    i32 pitem_order;
    u32 stage;
};

class HeaderControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr ITEM = DATA, BUF = DATA + 0x100, TEXT = DATA + 0x400, RECTP = DATA + 0x600,
                               LAYOUT = DATA + 0x700, WPOS = DATA + 0x740, HIT = DATA + 0x780,
                               ARR = DATA + 0x800;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64 wp, u64 lp, u64) -> u64 {
            Seen s{h, msg, 0, 0, 0, 0, 0, 0};
            if (msg == WM_NOTIFY) {
                s.code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
                if (s.code == NM_CUSTOMDRAW) {
                    s.stage = memory.read_u32(lp + (x64() ? 24 : 12)).value();
                } else {
                    const u32 b = x64() ? 24 : 12;
                    s.item = static_cast<i32>(memory.read_u32(lp + b).value());
                    const u64 pitem = x64() ? memory.read_u64(lp + b + 8).value() : memory.read_u32(lp + b + 8).value();
                    if (pitem != 0 && s.code != HDN_GETDISPINFOW) {
                        s.pitem_mask = memory.read_u32(pitem).value();
                        s.pitem_cxy = static_cast<i32>(memory.read_u32(pitem + 4).value());
                        s.pitem_order = static_cast<i32>(memory.read_u32(pitem + (x64() ? 44 : 32)).value());
                    }
                }
            }
            if (msg == WM_DRAWITEM) drawitem_state = memory.read_u32(lp + 16).value();
            seen.push_back(s);
            if (msg == WM_NOTIFY && s.code == veto_code) return 1;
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

    HWND make_header(u32 style = 0x560000c2) {
        WindowData d;
        d.class_name = L"SysHeader32";
        d.style = style;
        d.parent = parent;
        d.ctrl_id = 77;
        d.visible = true;
        d.rect = {0, 0, 500, 24};
        d.client_rect = {0, 0, 500, 24};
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
    i64 sendi(HWND hwnd, u32 msg, u64 wp, u64 lp) {
        const u64 r = send(hwnd, msg, wp, lp);
        return x64() ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    }

    // HDITEMW offsets (header_probe build; SDK CommCtrl.h).
    u32 o_text() const { return 8; }
    u32 o_hbm() const { return x64() ? 16 : 12; }
    u32 o_cch() const { return x64() ? 24 : 16; }
    u32 o_fmt() const { return x64() ? 28 : 20; }
    u32 o_lparam() const { return x64() ? 32 : 24; }
    u32 o_image() const { return x64() ? 40 : 28; }
    u32 o_order() const { return x64() ? 44 : 32; }
    u32 size() const { return x64() ? 72 : 48; }

    void write_ptr(GuestAddr at, u64 v) {
        if (x64()) (void)memory.write_u64(at, v); else (void)memory.write_u32(at, static_cast<u32>(v));
    }
    void write_text(GuestAddr at, const std::u16string& s) {
        for (usize i = 0; i < s.size(); ++i) (void)memory.write_u16(at + i * 2, s[i]);
        (void)memory.write_u16(at + s.size() * 2, 0);
    }
    std::u16string read_text(GuestAddr at, usize max = 64) {
        std::u16string s;
        for (usize i = 0; i < max; ++i) {
            const u16 c = memory.read_u16(at + i * 2).value();
            if (!c) break;
            s.push_back(c);
        }
        return s;
    }
    void clear_item(u32 fill = 0) {
        for (u32 i = 0; i < 80; i += 4) (void)memory.write_u32(ITEM + i, fill);
    }

    i64 insert(HWND h, i32 at, u32 mask, const char16_t* text, i32 cxy, u32 fmt = 0, i32 order = 0,
               u64 lparam = 0, i32 image = 0) {
        clear_item();
        (void)memory.write_u32(ITEM, mask);
        (void)memory.write_u32(ITEM + 4, static_cast<u32>(cxy));
        if (text) { write_text(TEXT, text); write_ptr(ITEM + o_text(), TEXT); }
        (void)memory.write_u32(ITEM + o_fmt(), fmt);
        write_ptr(ITEM + o_lparam(), lparam);
        (void)memory.write_u32(ITEM + o_image(), static_cast<u32>(image));
        (void)memory.write_u32(ITEM + o_order(), static_cast<u32>(order));
        return sendi(h, HDM_INSERTITEMW, static_cast<u64>(static_cast<i64>(at)), ITEM);
    }
    void three(HWND h) {  // header_probe "state reset 3": Name 100, Size 80, Type 120
        insert(h, 0, HDI_TEXT | HDI_WIDTH | HDI_FORMAT | HDI_LPARAM, u"Name", 100, HDF_STRING, 0, 0x100);
        insert(h, 1, HDI_TEXT | HDI_WIDTH | HDI_FORMAT | HDI_LPARAM, u"Size", 80, HDF_STRING, 0, 0x101);
        insert(h, 2, HDI_TEXT | HDI_WIDTH | HDI_FORMAT | HDI_LPARAM, u"Type", 120, HDF_STRING, 0, 0x102);
    }
    Rect rect(HWND h, i32 i) {
        (void)send(h, HDM_GETITEMRECT, static_cast<u64>(i), RECTP);
        return {static_cast<i32>(memory.read_u32(RECTP).value()), static_cast<i32>(memory.read_u32(RECTP + 4).value()),
                static_cast<i32>(memory.read_u32(RECTP + 8).value()), static_cast<i32>(memory.read_u32(RECTP + 12).value())};
    }
    std::vector<i32> order(HWND h) {
        const i32 n = static_cast<i32>(send(h, HDM_GETITEMCOUNT, 0, 0));
        EXPECT_EQ(send(h, HDM_GETORDERARRAY, static_cast<u64>(n), ARR), 1u);
        std::vector<i32> out;
        for (i32 i = 0; i < n; ++i) out.push_back(static_cast<i32>(memory.read_u32(ARR + 4 * i).value()));
        return out;
    }
    std::pair<i64, u32> hit(HWND h, i32 x, i32 y) {
        (void)memory.write_u32(HIT, static_cast<u32>(x));
        (void)memory.write_u32(HIT + 4, static_cast<u32>(y));
        const i64 r = sendi(h, HDM_HITTEST, 0, HIT);
        EXPECT_EQ(static_cast<i32>(memory.read_u32(HIT + 12).value()), r);
        return {r, memory.read_u32(HIT + 8).value()};
    }
    std::vector<i32> codes() {
        std::vector<i32> out;
        for (const auto& s : seen)
            if (s.msg == WM_NOTIFY && s.hwnd == parent && s.code != NM_CUSTOMDRAW) out.push_back(s.code);
        return out;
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
    u64 prepaint_ret = 0, item_ret = 0;
    u32 drawitem_state = 0xFFFFFFFF;
};

INSTANTIATE_TEST_SUITE_P(Bitness, HeaderControlTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace

TEST_P(HeaderControlTest, InsertClampsFailsAndDefaultsTheFormat) {
    const HWND h = make_header();
    EXPECT_EQ(send(h, HDM_GETITEMCOUNT, 0, 0), 0u);                           // "empty=0"
    EXPECT_EQ(insert(h, 0, 0xF, u"Alpha", 100, HDF_STRING, 0, 0x11), 0);      // ins0 ret=0
    EXPECT_EQ(insert(h, 5, 0xF, u"Beta", 80, HDF_CENTER | HDF_STRING, 0, 0x22), 1);  // ins5 ret=1
    EXPECT_EQ(insert(h, -1, 0xF, u"X", 10), -1);                              // ins-1 ret=-1
    EXPECT_EQ(insert(h, 2, 0, u"X", 10), -1);                                 // ins_mask0 ret=-1
    EXPECT_EQ(sendi(h, HDM_INSERTITEMW, 0, 0), -1);                           // lParam=NULL ret=-1
    // ins1_order0: text without HDI_FORMAT -> HDF_STRING; order 0 shifts.
    EXPECT_EQ(insert(h, 1, HDI_TEXT | HDI_WIDTH | HDI_ORDER, u"Delta", 50, 0, 0), 1);
    EXPECT_EQ(order(h), (std::vector<i32>{1, 0, 2}));
    EXPECT_EQ(rect(h, 0).left, 50);
    EXPECT_EQ(rect(h, 1).right, 50);
    EXPECT_EQ(rect(h, 2).left, 150);
    // ins_width_only / ins_text_null: fmt 0; a negative width is 0.
    EXPECT_EQ(insert(h, 100, HDI_WIDTH, nullptr, 25), 3);
    EXPECT_EQ(insert(h, 100, HDI_WIDTH | HDI_TEXT, u"Neg", -10), 4);
    clear_item();
    (void)memory.write_u32(ITEM, HDI_FORMAT | HDI_WIDTH);
    EXPECT_EQ(send(h, HDM_GETITEMW, 3, ITEM), 1u);
    EXPECT_EQ(memory.read_u32(ITEM + o_fmt()).value(), 0u);
    EXPECT_EQ(send(h, HDM_GETITEMW, 4, ITEM), 1u);
    EXPECT_EQ(memory.read_u32(ITEM + o_fmt()).value(), HDF_STRING);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 0u);
    EXPECT_TRUE(codes().empty());  // insert sends nothing
}

TEST_P(HeaderControlTest, GetItemWritesOnlyMaskedFieldsAndTruncatesText) {
    const HWND h = make_header();
    insert(h, 0, HDI_TEXT | HDI_WIDTH | HDI_FORMAT | HDI_LPARAM | HDI_IMAGE, u"Name", 100,
           HDF_STRING | HDF_IMAGE, 0, 100, 3);
    const auto get = [&](u32 mask, i32 cch, GuestAddr buf = BUF) {
        clear_item(0xCCCCCCCC);
        for (u32 i = 0; i < 16; ++i) (void)memory.write_u16(BUF + i * 2, u'x');
        (void)memory.write_u32(ITEM, mask);
        write_ptr(ITEM + o_text(), buf);
        (void)memory.write_u32(ITEM + o_cch(), static_cast<u32>(cch));
        return send(h, HDM_GETITEMW, 0, ITEM);
    };
    EXPECT_EQ(get(HDI_WIDTH, 16), 1u);
    EXPECT_EQ(memory.read_u32(ITEM + 4).value(), 100u);
    EXPECT_EQ(memory.read_u32(ITEM + o_fmt()).value(), 0xCCCCCCCCu);
    EXPECT_EQ(get(HDI_TEXT, 3), 1u);   // "Na\0"
    EXPECT_EQ(read_text(BUF), u"Na");
    EXPECT_EQ(memory.read_u16(BUF + 6).value(), u'x');
    EXPECT_EQ(get(HDI_TEXT, 1), 1u);   // "\0"
    EXPECT_EQ(memory.read_u16(BUF).value(), 0u);
    EXPECT_EQ(get(HDI_TEXT, 0), 1u);   // untouched
    EXPECT_EQ(memory.read_u16(BUF).value(), u'x');
    EXPECT_EQ(get(HDI_TEXT, 10, 0), 1u);  // psz NULL
    EXPECT_EQ(get(HDI_STATE, 16), 1u);    // writes nothing
    EXPECT_EQ(memory.read_u32(ITEM + (x64() ? 64 : 44)).value(), 0xCCCCCCCCu);
    EXPECT_EQ(get(HDI_FILTER, 16), 0u);   // HDI_FILTER with a garbage type fails
    EXPECT_EQ(get(0xFFFFFFFF, 16), 1u);   // -> mask 0x1f
    EXPECT_EQ(memory.read_u32(ITEM).value(), 0x1Fu);
    EXPECT_EQ(memory.read_u32(ITEM + o_image()).value(), 0xCCCCCCCCu);
    EXPECT_EQ(get(HDI_WIDTH, 16), 1u);
    EXPECT_EQ(send(h, HDM_GETITEMW, 1, ITEM), 0u);
    EXPECT_EQ(send(h, HDM_GETITEMW, static_cast<u64>(-1), ITEM), 0u);
    EXPECT_EQ(send(h, HDM_GETITEMW, 0, 0), 0u);
}

TEST_P(HeaderControlTest, SetItemNotifiesAndChangingVetoes) {
    const HWND h = make_header();
    three(h);
    seen.clear();
    clear_item();
    (void)memory.write_u32(ITEM, HDI_WIDTH);
    (void)memory.write_u32(ITEM + 4, 130);
    EXPECT_EQ(send(h, HDM_SETITEMW, 0, ITEM), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_ITEMCHANGINGW, HDN_ITEMCHANGEDW}));
    EXPECT_EQ(seen.front().pitem_mask, HDI_WIDTH);
    EXPECT_EQ(seen.front().pitem_cxy, 130);
    seen.clear();
    veto_code = HDN_ITEMCHANGINGW;
    (void)memory.write_u32(ITEM + 4, 50);
    EXPECT_EQ(send(h, HDM_SETITEMW, 0, ITEM), 0u);
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_ITEMCHANGINGW}));
    EXPECT_EQ(rect(h, 0).right, 130);
    veto_code = 0;
    // order=0 moves item 2 first; order 99 is ignored.
    clear_item();
    (void)memory.write_u32(ITEM, HDI_ORDER);
    (void)memory.write_u32(ITEM + o_order(), 0);
    EXPECT_EQ(send(h, HDM_SETITEMW, 2, ITEM), 1u);
    EXPECT_EQ(order(h), (std::vector<i32>{2, 0, 1}));
    (void)memory.write_u32(ITEM + o_order(), 99);
    EXPECT_EQ(send(h, HDM_SETITEMW, 0, ITEM), 1u);
    EXPECT_EQ(order(h), (std::vector<i32>{2, 0, 1}));
    EXPECT_EQ(send(h, HDM_SETITEMW, 3, ITEM), 0u);   // == count
    EXPECT_EQ(send(h, HDM_SETITEMW, static_cast<u64>(-1), ITEM), 0u);
    seen.clear();
    (void)memory.write_u32(ITEM, 0);
    EXPECT_EQ(send(h, HDM_SETITEMW, 0, ITEM), 1u);   // mask 0: TRUE, no notification
    EXPECT_TRUE(codes().empty());
    // ORDERTOINDEX echoes an out-of-range position.
    EXPECT_EQ(sendi(h, HDM_ORDERTOINDEX, 0, 0), 2);
    EXPECT_EQ(sendi(h, HDM_ORDERTOINDEX, static_cast<u64>(-1), 0), -1);
    EXPECT_EQ(sendi(h, HDM_ORDERTOINDEX, 3, 0), 3);
}

TEST_P(HeaderControlTest, OrderArrayNeedsExactCountAndNormalises) {
    const HWND h = make_header();
    three(h);
    insert(h, 3, HDI_TEXT | HDI_WIDTH, u"Date", 60);
    const auto set = [&](std::vector<i32> a, u64 n) {
        for (usize i = 0; i < a.size(); ++i) (void)memory.write_u32(ARR + 4 * i, static_cast<u32>(a[i]));
        return send(h, HDM_SETORDERARRAY, n, ARR);
    };
    EXPECT_EQ(set({3, 1, 0, 2}, 4), 1u);
    EXPECT_EQ(order(h), (std::vector<i32>{3, 1, 0, 2}));
    EXPECT_EQ(set({0, 0, 1, 2}, 4), 1u);  // header_probe "dup setorder" -> 3 0 1 2
    EXPECT_EQ(order(h), (std::vector<i32>{3, 0, 1, 2}));
    EXPECT_EQ(set({0, 1, 2, 9}, 4), 1u);  // "oob setorder" -> 0 1 2 3
    EXPECT_EQ(order(h), (std::vector<i32>{0, 1, 2, 3}));
    EXPECT_EQ(set({2, 1, 0}, 3), 0u);
    EXPECT_EQ(send(h, HDM_GETORDERARRAY, 3, ARR), 0u);
    EXPECT_EQ(send(h, HDM_GETORDERARRAY, 5, ARR), 0u);
    // insert at 1 with HDI_ORDER 0 -> orders 1 0 2 3 4; delete 0 renumbers.
    EXPECT_EQ(insert(h, 1, HDI_TEXT | HDI_WIDTH | HDI_ORDER, u"New", 33, 0, 0), 1);
    EXPECT_EQ(order(h), (std::vector<i32>{1, 0, 2, 3, 4}));
    EXPECT_EQ(send(h, HDM_DELETEITEM, 0, 0), 1u);
    EXPECT_EQ(order(h), (std::vector<i32>{0, 1, 2, 3}));
    EXPECT_EQ(send(h, HDM_DELETEITEM, 99, 0), 0u);
    EXPECT_EQ(send(h, HDM_DELETEITEM, static_cast<u64>(-1), 0), 0u);
}

TEST_P(HeaderControlTest, LayoutRectsAndHitTestZones) {
    const HWND h = make_header();
    three(h);
    EXPECT_EQ(rect(h, 1).left, 100);
    EXPECT_EQ(rect(h, 1).right, 180);
    EXPECT_EQ(rect(h, 1).bottom, 24);
    EXPECT_EQ(send(h, HDM_GETITEMRECT, 3, RECTP), 0u);
    // HDM_LAYOUT: WINDOWPOS {after NULL, x, y, cx, cy, 0x14}, prc->top += cy.
    (void)memory.write_u32(RECTP, 10); (void)memory.write_u32(RECTP + 4, 20);
    (void)memory.write_u32(RECTP + 8, 310); (void)memory.write_u32(RECTP + 12, 220);
    write_ptr(LAYOUT, RECTP);
    write_ptr(LAYOUT + (x64() ? 8 : 4), WPOS);
    EXPECT_EQ(send(h, HDM_LAYOUT, 0, LAYOUT), 1u);
    const u32 xo = x64() ? 16 : 8;
    EXPECT_EQ(memory.read_u32(WPOS + xo).value(), 10u);
    EXPECT_EQ(memory.read_u32(WPOS + xo + 4).value(), 20u);
    EXPECT_EQ(memory.read_u32(WPOS + xo + 8).value(), 300u);
    const u32 cy = memory.read_u32(WPOS + xo + 12).value();
    EXPECT_EQ(memory.read_u32(WPOS + xo + 16).value(), 0x14u);
    EXPECT_EQ(memory.read_u32(RECTP + 4).value(), 20u + cy);
    EXPECT_EQ(send(h, HDM_LAYOUT, 0, 0), 0u);
    // Heights: max(24, tmHeight + 4); +tmHeight + 5 with HDS_FILTERBAR.
    EXPECT_EQ(layout_height(13, 0), 24);
    EXPECT_EQ(layout_height(16, 0), 24);
    EXPECT_EQ(layout_height(45, 0), 49);
    EXPECT_EQ(layout_height(13, HDS_FILTERBAR), 42);
    EXPECT_EQ(layout_height(45, HDS_FILTERBAR), 99);
    EXPECT_EQ(layout_height(13, HDS_HIDDEN), 0);
    // header_probe "hittest (items 100,80,120; header height 24)".
    for (i32 x = 0; x <= 91; ++x) EXPECT_EQ(hit(h, x, 12), std::make_pair(i64{0}, HHT_ONHEADER)) << x;
    for (i32 x = 92; x <= 107; ++x) EXPECT_EQ(hit(h, x, 12), std::make_pair(i64{0}, HHT_ONDIVIDER)) << x;
    for (i32 x = 108; x <= 171; ++x) EXPECT_EQ(hit(h, x, 12), std::make_pair(i64{1}, HHT_ONHEADER)) << x;
    for (i32 x = 292; x <= 307; ++x) EXPECT_EQ(hit(h, x, 12), std::make_pair(i64{2}, HHT_ONDIVIDER)) << x;
    for (i32 x = 308; x <= 320; ++x) EXPECT_EQ(hit(h, x, 12), std::make_pair(i64{-1}, HHT_NOWHERE)) << x;
    EXPECT_EQ(hit(h, 50, -1).second, HHT_ABOVE);
    EXPECT_EQ(hit(h, 50, 24).second, HHT_BELOW);
    EXPECT_EQ(hit(h, -1, 12).second, HHT_TOLEFT);
    EXPECT_EQ(hit(h, 600, 12).second, HHT_TORIGHT);
    EXPECT_EQ(hit(h, -1, -1).second, HHT_ABOVE | HHT_TOLEFT);
    EXPECT_EQ(hit(h, 600, 29).second, HHT_BELOW | HHT_TORIGHT);
    EXPECT_EQ(sendi(h, HDM_HITTEST, 0, 0), -1);
}

TEST(HeaderModel, ZeroWidthItemOpensItsDivider) {
    // header_probe "with a 0-width item at index 1 (widths 100,0,80)".
    HeaderModel model;
    HeaderItem a; a.cxy = 100;
    HeaderItem b; b.cxy = 0;
    HeaderItem c; c.cxy = 80;
    insert_item(model, 0, a, std::nullopt);
    insert_item(model, 1, b, std::nullopt);
    insert_item(model, 2, c, std::nullopt);
    const auto at = [&](i32 x) { const auto r = hit_test(model, x, 12, 500, 24); return std::make_pair(r.item, r.flags); };
    EXPECT_EQ(at(91), std::make_pair(0, HHT_ONHEADER));
    for (i32 x = 92; x <= 99; ++x) EXPECT_EQ(at(x), std::make_pair(0, HHT_ONDIVIDER)) << x;
    EXPECT_EQ(at(100), std::make_pair(1, HHT_ONDIVIDER));
    for (i32 x = 101; x <= 107; ++x) EXPECT_EQ(at(x), std::make_pair(1, HHT_ONDIVOPEN)) << x;
    EXPECT_EQ(at(108), std::make_pair(2, HHT_ONHEADER));
    for (i32 x = 172; x <= 187; ++x) EXPECT_EQ(at(x), std::make_pair(2, HHT_ONDIVIDER)) << x;
    EXPECT_EQ(at(188), std::make_pair(-1, HHT_NOWHERE));
    // SETHOTDIVIDER(TRUE, pt) with widths 100,80,120 (dividers 0,100,180,300).
    HeaderModel m2;
    for (i32 w : {100, 80, 120}) { HeaderItem it; it.cxy = w; insert_item(m2, m2.count(), it, std::nullopt); }
    EXPECT_EQ(divider_from_x(m2, 101), 1);
    EXPECT_EQ(divider_from_x(m2, 10), 0);
    EXPECT_EQ(divider_from_x(m2, 170), 2);
    EXPECT_EQ(divider_from_x(m2, 500), 3);
    EXPECT_EQ(divider_from_x(m2, -5), 0);
}

TEST_P(HeaderControlTest, MouseClickTrackVetoAndDragSequences) {
    const HWND h = make_header();
    three(h);
    // Click inside item 0: HDN_ITEMCLICKW, NM_RELEASEDCAPTURE.
    seen.clear();
    (void)send(h, WM_LBUTTONDOWN, 1, pt(50, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(50, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_ITEMCLICKW, NM_RELEASEDCAPTURE}));
    // Divider track 100 -> 130.
    seen.clear();
    (void)send(h, WM_LBUTTONDOWN, 1, pt(100, 12));
    for (i32 x : {110, 120, 130}) (void)send(h, WM_MOUSEMOVE, 1, pt(x, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(130, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_BEGINTRACKW, HDN_TRACKW, HDN_TRACKW, HDN_TRACKW, HDN_ENDTRACKW,
                                         HDN_ITEMCHANGINGW, HDN_ITEMCHANGEDW, NM_RELEASEDCAPTURE}));
    std::vector<i32> widths;
    for (const auto& s : seen) if (s.code == HDN_TRACKW) widths.push_back(s.pitem_cxy);
    EXPECT_EQ(widths, (std::vector<i32>{110, 120, 130}));
    EXPECT_EQ(rect(h, 0).right, 130);
    // BEGINTRACK veto ends the track at once.
    seen.clear();
    veto_code = HDN_BEGINTRACKW;
    (void)send(h, WM_LBUTTONDOWN, 1, pt(130, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(150, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(150, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_BEGINTRACKW, NM_RELEASEDCAPTURE}));
    EXPECT_EQ(rect(h, 0).right, 130);
    // ITEMCHANGING veto keeps the old width.
    seen.clear();
    veto_code = HDN_ITEMCHANGINGW;
    (void)send(h, WM_LBUTTONDOWN, 1, pt(130, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(150, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(150, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_BEGINTRACKW, HDN_TRACKW, HDN_ENDTRACKW, HDN_ITEMCHANGINGW,
                                         NM_RELEASEDCAPTURE}));
    EXPECT_EQ(rect(h, 0).right, 130);
    veto_code = 0;
    // Divider double-click; item double-click.
    seen.clear();
    (void)send(h, WM_LBUTTONDBLCLK, 1, pt(126, 12));
    (void)send(h, WM_LBUTTONDBLCLK, 1, pt(50, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_DIVIDERDBLCLICKW, HDN_ITEMDBLCLICKW}));
    // Right click: NM_RCLICK then WM_CONTEXTMENU to the parent.
    seen.clear();
    (void)send(h, WM_RBUTTONUP, 0, pt(170, 12));
    ASSERT_GE(seen.size(), 2u);
    EXPECT_EQ(codes(), (std::vector<i32>{NM_RCLICK}));
    EXPECT_EQ(seen.back().msg, WM_CONTEXTMENU);
    EXPECT_EQ(seen.back().hwnd, parent);
    // Drag item 0 (widths 130,80,120) to 250: BEGINDRAG, ENDDRAG order 2.
    seen.clear();
    (void)send(h, WM_LBUTTONDOWN, 1, pt(20, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(25, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(60, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(250, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(250, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_BEGINDRAG, HDN_ENDDRAG, NM_RELEASEDCAPTURE}));
    for (const auto& s : seen)
        if (s.code == HDN_ENDDRAG) { EXPECT_EQ(s.pitem_mask, HDI_ORDER); EXPECT_EQ(s.pitem_order, 2); }
    EXPECT_EQ(order(h), (std::vector<i32>{1, 2, 0}));
    // BEGINDRAG refused: asked again on the next move, nothing reordered.
    seen.clear();
    veto_code = HDN_BEGINDRAG;
    (void)send(h, WM_LBUTTONDOWN, 1, pt(20, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(60, 12));
    (void)send(h, WM_MOUSEMOVE, 1, pt(250, 12));
    (void)send(h, WM_LBUTTONUP, 0, pt(250, 12));
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_BEGINDRAG, HDN_BEGINDRAG, NM_RELEASEDCAPTURE}));
    EXPECT_EQ(order(h), (std::vector<i32>{1, 2, 0}));
}

TEST_P(HeaderControlTest, CustomDrawStagesAndOwnerDraw) {
    const HWND h = make_header();
    three(h);
    const u32 dc = gdi.create_compatible_dc(0);
    const u32 bmp = gdi.create_compatible_bitmap(dc, 500, 24);
    (void)gdi.select_object(dc, bmp);
    const auto stages = [&]() {
        std::vector<u32> out;
        for (const auto& s : seen) if (s.code == NM_CUSTOMDRAW) out.push_back(s.stage);
        return out;
    };
    // CDRF_DODEFAULT: PREPAINT only.
    seen.clear();
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    EXPECT_EQ(stages(), (std::vector<u32>{0x1}));
    // NOTIFYITEMDRAW | NOTIFYPOSTPAINT, items NOTIFYPOSTPAINT.
    seen.clear();
    prepaint_ret = 0x30;
    item_ret = 0x10;
    (void)send(h, WM_PAINT, dc, 0);
    EXPECT_EQ(stages(), (std::vector<u32>{0x1, 0x10001, 0x10002, 0x10001, 0x10002, 0x10001, 0x10002, 0x2}));
    // HDF_OWNERDRAW: WM_DRAWITEM (CtlType ODT_HEADER) replaces ITEMPREPAINT.
    clear_item();
    (void)memory.write_u32(ITEM, HDI_FORMAT);
    (void)memory.write_u32(ITEM + o_fmt(), HDF_OWNERDRAW);
    EXPECT_EQ(send(h, HDM_SETITEMW, 1, ITEM), 1u);
    seen.clear();
    prepaint_ret = 0x20;
    item_ret = 0;
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    std::vector<u32> msgs;
    for (const auto& s : seen) msgs.push_back(s.msg == WM_DRAWITEM ? 0xD : s.stage);
    EXPECT_EQ(msgs, (std::vector<u32>{0x1, 0x10001, 0xD, 0x10001}));
    EXPECT_EQ(drawitem_state, 0u);
}

TEST_P(HeaderControlTest, MiscMessagesMatchTheProbe) {
    const HWND h = make_header();
    EXPECT_EQ(send(h, CCM_GETVERSION, 0, 0), 6u);
    EXPECT_EQ(send(h, CCM_SETVERSION, 5, 0), 6u);
    EXPECT_EQ(send(h, CCM_GETUNICODEFORMAT, 0, 0), 1u);
    EXPECT_EQ(send(h, CCM_SETUNICODEFORMAT, 0, 0), 1u);
    EXPECT_EQ(send(h, CCM_SETUNICODEFORMAT, 1, 0), 0u);
    EXPECT_EQ(send(h, HDM_GETBITMAPMARGIN, 0, 0), 6u);
    EXPECT_EQ(send(h, HDM_SETBITMAPMARGIN, 10, 0), 1u);
    EXPECT_EQ(send(h, HDM_GETBITMAPMARGIN, 0, 0), 10u);
    EXPECT_EQ(send(h, HDM_SETFILTERCHANGETIMEOUT, 0, 500), 1000u);
    EXPECT_EQ(send(h, HDM_GETIMAGELIST, 0, 0), 0u);
    EXPECT_EQ(send(h, HDM_SETIMAGELIST, HDSIL_NORMAL, 0x1234), 0u);
    EXPECT_EQ(send(h, HDM_SETIMAGELIST, 2, 0x5678), 0x1234u);  // any slot but STATE is NORMAL
    EXPECT_EQ(send(h, HDM_GETIMAGELIST, HDSIL_STATE, 0), 0u);
    EXPECT_EQ(send(h, HDM_GETFOCUSEDITEM, 0, 0), 0u);
    three(h);
    EXPECT_EQ(sendi(h, HDM_SETHOTDIVIDER, 0, 7), 7);
    EXPECT_EQ(sendi(h, HDM_SETHOTDIVIDER, 1, pt(170, 12)), 2);
    seen.clear();
    EXPECT_EQ(send(h, HDM_SETFOCUSEDITEM, 0, 2), 1u);
    EXPECT_EQ(codes(), (std::vector<i32>{HDN_ITEMCHANGINGW, HDN_ITEMCHANGINGW, HDN_ITEMCHANGEDW, HDN_ITEMCHANGEDW}));
    EXPECT_EQ(send(h, HDM_GETFOCUSEDITEM, 0, 0), 2u);
    EXPECT_EQ(send(h, HDM_SETFOCUSEDITEM, 0, 9), 0u);
    EXPECT_EQ(send(h, HDM_GETITEMDROPDOWNRECT, 0, RECTP), 0u);  // no HDF_SPLITBUTTON
    clear_item();
    (void)memory.write_u32(ITEM, HDI_FORMAT);
    (void)memory.write_u32(ITEM + o_fmt(), HDF_STRING | HDF_SPLITBUTTON);
    EXPECT_EQ(send(h, HDM_SETITEMW, 0, ITEM), 1u);
    EXPECT_EQ(send(h, HDM_GETITEMDROPDOWNRECT, 0, RECTP), 1u);   // 83,0,98,24
    EXPECT_EQ(memory.read_u32(RECTP).value(), 83u);
    EXPECT_EQ(memory.read_u32(RECTP + 8).value(), 98u);
    EXPECT_EQ(send(h, HDM_GETOVERFLOWRECT, 0, RECTP), 1u);       // 490,3,498,24
    EXPECT_EQ(memory.read_u32(RECTP).value(), 490u);
    EXPECT_EQ(memory.read_u32(RECTP + 4).value(), 3u);
    EXPECT_EQ(memory.read_u32(RECTP + 8).value(), 498u);
}

// A list view's right click comes from its own WM_RBUTTONDOWN handling, in
// order with the message (Learn NM_RCLICK (list view), WM_CONTEXTMENU): the
// class procedure sends NM_RCLICK to the parent, then -- the parent leaving
// it unhandled -- WM_CONTEXTMENU, which DefWindowProc of the child passes to
// the parent with wParam the list view. WM_RBUTTONUP adds nothing. A
// subclass that takes WM_RBUTTONDOWN itself gets neither.
TEST_P(HeaderControlTest, ListViewRightButtonDownSendsRClickThenContextMenu) {
    WindowData d;
    d.class_name = L"SysListView32";
    d.style = 0x50010001;  // WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT
    d.parent = parent;
    d.ctrl_id = 88;
    d.visible = true;
    d.rect = {0, 0, 300, 200};
    d.client_rect = {0, 0, 300, 200};
    const HWND lv = hwnd_mgr.create(d);
    seen.clear();
    (void)send(lv, 0x0204 /*WM_RBUTTONDOWN*/, 2, pt(40, 60));
    EXPECT_EQ(codes(), (std::vector<i32>{NM_RCLICK}));
    ASSERT_FALSE(seen.empty());
    EXPECT_EQ(seen.back().msg, WM_CONTEXTMENU);
    EXPECT_EQ(seen.back().hwnd, parent);
    seen.clear();
    (void)send(lv, WM_RBUTTONUP, 0, pt(40, 60));
    EXPECT_TRUE(codes().empty());
    for (const auto& s : seen) EXPECT_NE(s.msg, WM_CONTEXTMENU);
}
