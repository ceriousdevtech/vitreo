// SPDX-License-Identifier: LGPL-2.1-only
// ComboBox geometry: the selection field's window height, the dropped height
// and the item heights. Expected values are from
// tools/oracle_probe/combobox_height_probe{32,64}.expected (x86 = x64):
// field window = CB_GETITEMHEIGHT(-1) + 6, field item = tmHeight + 2, list
// item = tmHeight; a 78-high creation drops 78; a larger SetWindowPos height
// sets the dropped height, a smaller one changes nothing; CB_SETITEMHEIGHT
// bounds; CB_GETDROPPEDCONTROLRECT returns 1.
#include <gtest/gtest.h>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <windowing/model/window_types.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <cstring>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {
constexpr u32 kWmCreate = 0x0001, kWmSetFont = 0x0030;
constexpr u32 kCbGetDroppedControlRect = 0x0152, kCbSetItemHeight = 0x0153, kCbGetItemHeight = 0x0154;
constexpr u32 kCbsSimple = 1, kCbsDropDownList = 3;
constexpr GuestAddr kScratch = 0x2000;
constexpr i64 kCbErr = -1;
}  // namespace

class ComboBoxGeometry : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (GetParam()) cpu_.init_long_mode();
        else cpu_.init_protected_mode();
        ASSERT_TRUE(memory_.map_region(0x1000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        sender_.set_gdi_manager(&gdi_);
        // SetWindowPos as swp_changing applies it: the control's size rule,
        // then the new rectangle.
        sender_.set_window_pos_hook([this](HWND h, i32, i32, i32 cx, i32 cy, u32) {
            i32 w = cx, hh = cy;
            sender_.adjust_common_control_size(h, w, hh);
            WindowData* win = hwnd_mgr_.find(h);
            win->rect.right = win->rect.left + w;
            win->rect.bottom = win->rect.top + hh;
        });
        WindowData parent;
        parent.parent = HWND_DESKTOP;
        parent.rect = {100, 50, 600, 450};
        parent.client_rect = {0, 0, 500, 400};
        parent_ = hwnd_mgr_.create(parent);
    }

    HWND make(u32 style) {
        WindowData c;
        c.parent = parent_;
        c.class_atom = 0x0085;
        c.class_name = L"ComboBox";
        c.style = WS::CHILD | WS::VISIBLE | style;
        c.rect = {10, 122, 109, 200};  // 99 x 78, as created
        c.client_rect = {0, 0, 99, 78};
        const HWND h = hwnd_mgr_.create(c);
        (void)call(h, kWmCreate, 0, 0);
        return h;
    }

    i64 call(HWND h, u32 msg, u64 w, u64 l) {
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        cpu_.gpr.rax = 0xDEADBEEF;
        (void)sender_.dispatch_combobox_geometry(m, h, msg, w, l, true);
        return static_cast<i64>(static_cast<i32>(cpu_.gpr.rax));
    }
    void resize(HWND h, i32 cy) {
        WindowData* win = hwnd_mgr_.find(h);
        // SetWindowPos(SWP_NOMOVE): the hook stands in for swp_changing.
        i32 w = win->rect.width(), hh = cy;
        sender_.adjust_common_control_size(h, w, hh);
        win->rect.bottom = win->rect.top + hh;
    }
    i32 height(HWND h) { return hwnd_mgr_.find(h)->rect.height(); }
    i32 dropped_height(HWND h) {
        EXPECT_EQ(call(h, kCbGetDroppedControlRect, 0, kScratch), 1);
        const i32 top = static_cast<i32>(memory_.read_u32(kScratch + 4).value_or(0));
        const i32 bottom = static_cast<i32>(memory_.read_u32(kScratch + 12).value_or(0));
        return bottom - top;
    }
    i32 tm(u64 font) {
        const u32 dc = gdi_.create_compatible_dc(0);
        const u32 old = font ? gdi_.select_object(dc, static_cast<u32>(font)) : 0;
        u8 buf[60] = {};
        i32 h = 0;
        if (gdi_.text_metrics_bytes(dc, true, buf)) std::memcpy(&h, buf, 4);
        if (old) (void)gdi_.select_object(dc, old);
        (void)gdi_.delete_dc(dc);
        return h;
    }

    GuestMemory memory_;
    cpu::CpuState cpu_;
    HwndManager hwnd_mgr_;
    MessageQueue queue_;
    CocoaBridge bridge_;
    MessageSendManager sender_{hwnd_mgr_, queue_, bridge_};
    HandleTable handles_;
    GdiManager gdi_{handles_};
    HWND parent_ = 0;
};

TEST_P(ComboBoxGeometry, DropDownWindowIsTheFieldAndTheCreatedHeightDrops) {
    const HWND c = make(kCbsDropDownList);
    const i32 sys = tm(0);
    ASSERT_GT(sys, 0);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-1), 0), sys + 2);
    EXPECT_EQ(call(c, kCbGetItemHeight, 0, 0), sys);
    EXPECT_EQ(height(c), sys + 2 + 6);      // "created h=24" with the 16-high system font
    EXPECT_EQ(dropped_height(c), 78);       // "dropped_h=78"
    // The dropped rectangle is in screen coordinates (parent client origin).
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(kScratch).value_or(0)), 100 + 10);
}

TEST_P(ComboBoxGeometry, FontChangeKeepsTheListPart) {
    const HWND c = make(kCbsDropDownList);
    const i32 list = dropped_height(c) - height(c);  // 54 on Windows
    const u64 font = gdi_.create_font_indirect(-24, 400, false, u"Segoe UI");
    ASSERT_NE(font, 0u);
    (void)call(c, kWmSetFont, font, 1);
    const i32 t = tm(font);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-1), 0), t + 2);
    EXPECT_EQ(call(c, kCbGetItemHeight, 0, 0), t);
    EXPECT_EQ(height(c), t + 8);
    EXPECT_EQ(dropped_height(c), t + 8 + list);  // "setfont dropped_h=75" = 21 + 54
}

TEST_P(ComboBoxGeometry, LargerSizeSetsTheDroppedHeightSmallerChangesNothing) {
    const HWND c = make(kCbsDropDownList);
    const i32 field = height(c);
    resize(c, 200);
    EXPECT_EQ(height(c), field);         // "resized h=21"
    EXPECT_EQ(dropped_height(c), 200);   // "dropped_h=200"
    resize(c, 10);
    EXPECT_EQ(height(c), field);         // "moved_small h=21"
    EXPECT_EQ(dropped_height(c), 200);   // unchanged
    // CB_SETITEMHEIGHT(-1, 30) grows the field and keeps the list part.
    EXPECT_EQ(call(c, kCbSetItemHeight, static_cast<u64>(-1), 30), 0);
    EXPECT_EQ(height(c), 36);                       // "setitemheight30 h=36"
    EXPECT_EQ(dropped_height(c), 36 + 200 - field); // 215 with a 21 field
}

TEST_P(ComboBoxGeometry, SimpleKeepsItsSize) {
    const HWND c = make(kCbsSimple);
    EXPECT_EQ(height(c), 78);           // "simple created h=78"
    resize(c, 200);
    EXPECT_EQ(height(c), 200);          // "simple resized h=200"
    resize(c, 10);
    EXPECT_EQ(height(c), 10);           // "simple moved_small h=10"
    EXPECT_EQ(dropped_height(c), 200);  // "simple moved_small dropped_h=200"
}

TEST_P(ComboBoxGeometry, SetItemHeightBounds) {
    const HWND c = make(kCbsDropDownList);
    // "errors": field 0..255 accepted, list 1..255; else CB_ERR.
    EXPECT_EQ(call(c, kCbSetItemHeight, static_cast<u64>(-1), 0), 0);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-1), 0), 0);
    EXPECT_EQ(call(c, kCbSetItemHeight, 0, 0), kCbErr);
    EXPECT_EQ(call(c, kCbSetItemHeight, static_cast<u64>(-1), 255), 0);
    EXPECT_EQ(call(c, kCbSetItemHeight, static_cast<u64>(-1), 256), kCbErr);
    EXPECT_EQ(call(c, kCbSetItemHeight, static_cast<u64>(-1), static_cast<u64>(static_cast<u32>(-5))), kCbErr);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-1), 0), 255);
    EXPECT_EQ(height(c), 261);  // "final_h=261"
    EXPECT_EQ(call(c, kCbSetItemHeight, 0, 1), 0);
    EXPECT_EQ(call(c, kCbSetItemHeight, 0, 256), kCbErr);
    // Any index of a fixed-height list sets and reads the list item height
    // ("setitemheight(5,20)=0 get(5)=20 get(0)=20 get(-2)=20 get(-1)=255").
    EXPECT_EQ(call(c, kCbSetItemHeight, 5, 20), 0);
    EXPECT_EQ(call(c, kCbGetItemHeight, 0, 0), 20);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-2), 0), 20);
    EXPECT_EQ(call(c, kCbGetItemHeight, static_cast<u64>(-1), 0), 255);
}

INSTANTIATE_TEST_SUITE_P(Bitness, ComboBoxGeometry, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
