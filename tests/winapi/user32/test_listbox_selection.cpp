// SPDX-License-Identifier: LGPL-2.1-only
// The LISTBOX class procedure's selection, keyboard and notification contract.
// Expected values: tools/oracle_probe/listbox_selection_probe{32,64}.expected
// (Windows 11, interactive desktop, x86 = x64). The list has 12 items and a
// client area of 6 rows, as in the probe.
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
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

namespace {
constexpr u32 kLbsNotify = 0x1, kLbsMultipleSel = 0x8, kLbsExtendedSel = 0x800, kLbsHasStrings = 0x40;
constexpr u32 kWmLButtonDown = 0x201, kWmLButtonUp = 0x202, kWmLButtonDblClk = 0x203, kWmKeyDown = 0x100,
              kWmChar = 0x102;
constexpr u32 kLbAddString = 0x180, kLbSetSel = 0x185, kLbSetCurSel = 0x186, kLbGetSel = 0x187,
              kLbGetCurSel = 0x188, kLbGetTopIndex = 0x18e, kLbGetSelCount = 0x190, kLbSelItemRange = 0x19b,
              kLbSelItemRangeEx = 0x183, kLbSetCaretIndex = 0x19e, kLbGetCaretIndex = 0x19f,
              kLbGetAnchorIndex = 0x19d, kLbGetItemHeight = 0x1a1, kLbResetContent = 0x184;
constexpr u64 kMkShift = 4, kMkControl = 8;
constexpr u32 kVkDown = 0x28, kVkUp = 0x26, kVkHome = 0x24, kVkEnd = 0x23, kVkPrior = 0x21, kVkNext = 0x22,
              kVkSpace = 0x20, kVkShift = 0x10;
constexpr GuestAddr kText = 0x2000;
const char* const kItems[] = {"alpha", "beta", "bravo", "charlie", "delta", "echo",
                              "foxtrot", "golf", "hotel", "india", "juliet", "kilo"};
}  // namespace

class ListBoxSelection : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (GetParam()) cpu_.init_long_mode();
        else cpu_.init_protected_mode();
        ASSERT_TRUE(memory_.map_region(0x1000, 0x10000, MemoryProtection::ReadWrite).is_ok());
        sender_.set_gdi_manager(&gdi_);
        sender_.set_key_state_provider([this](u32 vk) -> i16 { return vk == kVkShift && shift_ ? -32768 : 0; });
        // The owner records the WM_COMMAND notifications it is sent.
        sender_.set_wndproc_callback([this](HWND, u32 msg, u64 w, u64 l, u64) -> u64 {
            if (msg == 0x111 && static_cast<HWND>(l) == list_) notes_.push_back(static_cast<u32>(w >> 16));
            return 0;
        });
        WindowData owner;
        owner.parent = HWND_DESKTOP;
        owner.wndproc = 0x401000;
        owner.rect = {0, 0, 400, 300};
        owner.client_rect = {0, 0, 400, 300};
        owner_ = hwnd_mgr_.create(owner);
    }

    void make(u32 style) {
        WindowData c;
        c.parent = owner_;
        c.class_atom = 0x0083;
        c.class_name = L"ListBox";
        c.ctrl_id = 77;
        c.style = WS::CHILD | WS::VISIBLE | kLbsNotify | kLbsHasStrings | style;
        list_ = hwnd_mgr_.create(c);
        item_h_ = static_cast<i32>(call(kLbGetItemHeight, 0, 0));
        ASSERT_GT(item_h_, 0);
        WindowData* w = hwnd_mgr_.find(list_);
        w->rect = {10, 10, 160, 10 + 6 * item_h_};
        w->client_rect = {0, 0, 150, 6 * item_h_};
        for (const char* s : kItems) {
            ASSERT_TRUE(memory_.write_bytes(kText, reinterpret_cast<const u8*>(s), std::strlen(s) + 1).is_ok());
            (void)call(kLbAddString, 0, kText, true);
        }
        notes_.clear();
    }
    i64 call(u32 msg, u64 w, u64 l, bool ansi = true) {
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        cpu_.gpr.rax = 0xDEADBEEF;
        EXPECT_TRUE(sender_.dispatch_owner_draw_list(m, list_, msg, w, l, true, ansi)) << std::hex << msg;
        return static_cast<i64>(static_cast<i32>(cpu_.gpr.rax));
    }
    void click(i32 row, u64 mk = 0) {
        const u64 pt = static_cast<u64>((row * item_h_ + item_h_ / 2) << 16) | 5u;
        (void)call(kWmLButtonDown, 1 | mk, pt);
        (void)call(kWmLButtonUp, mk, pt);
    }
    void key(u32 vk, bool shift = false) {
        shift_ = shift;
        (void)call(kWmKeyDown, vk, 1);
        shift_ = false;
    }
    std::string sel() {
        std::string s;
        for (i32 i = 0; i < 12; ++i) {
            const i64 r = call(kLbGetSel, static_cast<u64>(i), 0);
            s += r > 0 ? '1' : (r == 0 ? '0' : 'e');
        }
        return s;
    }
    i64 cur() { return call(kLbGetCurSel, 0, 0); }
    i64 caret() { return call(kLbGetCaretIndex, 0, 0); }
    i64 anchor() { return call(kLbGetAnchorIndex, 0, 0); }
    i64 top() { return call(kLbGetTopIndex, 0, 0); }
    std::vector<u32> take_notes() { auto n = notes_; notes_.clear(); return n; }

    GuestMemory memory_;
    cpu::CpuState cpu_;
    HwndManager hwnd_mgr_;
    MessageQueue queue_;
    CocoaBridge bridge_;
    MessageSendManager sender_{hwnd_mgr_, queue_, bridge_};
    HandleTable handles_;
    GdiManager gdi_{handles_};
    HWND owner_ = 0, list_ = 0;
    i32 item_h_ = 16;
    bool shift_ = false;
    std::vector<u32> notes_;
};

const std::vector<u32> kSelChange{1};
const std::vector<u32> kNone{};

TEST_P(ListBoxSelection, SingleSelectionMouseAndKeyboard) {
    make(0);
    EXPECT_EQ(cur(), -1); EXPECT_EQ(caret(), 0); EXPECT_EQ(anchor(), -1);
    // "LB_SETCURSEL(2)=2", anchor unchanged; LB_SETSEL & co. are LB_ERR.
    EXPECT_EQ(call(kLbSetCurSel, 2, 0), 2);
    EXPECT_EQ(caret(), 2); EXPECT_EQ(anchor(), -1);
    EXPECT_EQ(call(kLbSetSel, 1, 4), -1);
    EXPECT_EQ(call(kLbSelItemRange, 1, (3u << 16) | 1u), -1);
    EXPECT_EQ(call(kLbSelItemRangeEx, 5, 3), -1);
    EXPECT_EQ(call(kLbSetCaretIndex, 6, 0), -1);
    EXPECT_EQ(call(kLbGetSelCount, 0, 0), -1);
    (void)call(kLbSetCurSel, static_cast<u64>(-1), 0);
    EXPECT_EQ(cur(), -1);
    // A click selects and always notifies ("click0_again").
    click(1); EXPECT_EQ(cur(), 1); EXPECT_EQ(take_notes(), kSelChange);
    click(0); EXPECT_EQ(cur(), 0); EXPECT_EQ(anchor(), 0); EXPECT_EQ(take_notes(), kSelChange);
    click(0); EXPECT_EQ(cur(), 0); EXPECT_EQ(take_notes(), kSelChange);
    click(3, kMkShift); EXPECT_EQ(sel(), "000100000000");
    click(2);
    // Keyboard: moves notify, Space does not; PageUp/Down by rows - 1.
    key(kVkDown); EXPECT_EQ(cur(), 3); EXPECT_EQ(take_notes().back(), 1u);
    key(kVkSpace); EXPECT_EQ(take_notes(), kNone);
    key(kVkHome); EXPECT_EQ(cur(), 0);
    key(kVkEnd); EXPECT_EQ(cur(), 11); EXPECT_EQ(top(), 6);
    key(kVkPrior); EXPECT_EQ(cur(), 6);
    key(kVkNext); EXPECT_EQ(cur(), 11);
    take_notes();
    key(kVkEnd, true); EXPECT_EQ(take_notes(), kNone);  // no move, no notification
    // Type-ahead: next item after the caret starting with the character.
    (void)call(kWmChar, 'c', 1); EXPECT_EQ(cur(), 3); EXPECT_EQ(top(), 3);
    (void)call(kWmChar, 'b', 1); EXPECT_EQ(cur(), 1);
    (void)call(kWmChar, 'b', 1); EXPECT_EQ(cur(), 2);
    take_notes();
    (void)call(kWmChar, 'z', 1); EXPECT_EQ(cur(), 2); EXPECT_EQ(take_notes(), kNone);
    // Double click: LBN_DBLCLK only for the second click.
    const u64 pt = static_cast<u64>((1 * item_h_ + item_h_ / 2) << 16) | 5u;
    (void)call(kWmLButtonDown, 1, pt); (void)call(kWmLButtonUp, 0, pt);
    (void)call(kWmLButtonDblClk, 1, pt); (void)call(kWmLButtonUp, 0, pt);
    EXPECT_EQ(take_notes(), (std::vector<u32>{1, 2}));
    // Out of range LB_SETCURSEL keeps the selection.
    EXPECT_EQ(call(kLbSetCurSel, 99, 0), -1);
    EXPECT_EQ(cur(), 2);
    // LB_RESETCONTENT: caret 0, anchor kept.
    const i64 a = anchor();
    (void)call(kLbResetContent, 0, 0);
    EXPECT_EQ(cur(), -1); EXPECT_EQ(caret(), 0); EXPECT_EQ(anchor(), a);
}

TEST_P(ListBoxSelection, MultipleSelection) {
    make(kLbsMultipleSel);
    EXPECT_EQ(cur(), 0);  // the caret
    EXPECT_EQ(call(kLbSetCurSel, 2, 0), -1);
    EXPECT_EQ(call(kLbSetSel, 1, 4), 0);
    EXPECT_EQ(sel(), "000010000000"); EXPECT_EQ(caret(), 4); EXPECT_EQ(anchor(), 4);
    EXPECT_EQ(call(kLbSetSel, 0, static_cast<u64>(-1)), 0);
    EXPECT_EQ(call(kLbGetSelCount, 0, 0), 0); EXPECT_EQ(caret(), 4);
    EXPECT_EQ(call(kLbSelItemRange, 1, (3u << 16) | 1u), 0); EXPECT_EQ(sel(), "011100000000");
    EXPECT_EQ(call(kLbSelItemRangeEx, 5, 3), 0); EXPECT_EQ(sel(), "011000000000");
    EXPECT_EQ(call(kLbSetCaretIndex, 6, 0), 0); EXPECT_EQ(top(), 1);
    (void)call(kLbSetSel, 0, static_cast<u64>(-1));
    // Clicks toggle (top is 1: row 1 is item 2).
    click(1); EXPECT_EQ(sel(), "001000000000"); EXPECT_EQ(take_notes(), kSelChange);
    click(0); EXPECT_EQ(sel(), "011000000000");
    click(0); EXPECT_EQ(sel(), "001000000000");
    click(3, kMkShift); EXPECT_EQ(sel(), "001010000000"); EXPECT_EQ(anchor(), 4);
    take_notes();
    // Navigation moves only the caret and always notifies; Space toggles.
    key(kVkDown); EXPECT_EQ(caret(), 5); EXPECT_EQ(sel(), "001010000000"); EXPECT_EQ(take_notes(), kSelChange);
    key(kVkSpace); EXPECT_EQ(sel(), "001011000000"); EXPECT_EQ(anchor(), 5); EXPECT_EQ(take_notes(), kSelChange);
    key(kVkEnd); key(kVkEnd, true); EXPECT_EQ(take_notes(), (std::vector<u32>{1, 1}));
}

TEST_P(ListBoxSelection, ExtendedSelection) {
    make(kLbsExtendedSel);
    // "click1" .. "click2" with top 0.
    click(1); EXPECT_EQ(sel(), "010000000000"); EXPECT_EQ(anchor(), 1);
    click(4, kMkShift); EXPECT_EQ(sel(), "011110000000"); EXPECT_EQ(anchor(), 1); EXPECT_EQ(caret(), 4);
    click(5, kMkControl); EXPECT_EQ(sel(), "011111000000"); EXPECT_EQ(anchor(), 5);
    click(5, kMkControl); EXPECT_EQ(sel(), "011110000000");
    click(3); EXPECT_EQ(sel(), "000100000000");
    take_notes();
    key(kVkDown); EXPECT_EQ(sel(), "000010000000"); EXPECT_EQ(anchor(), 4);
    key(kVkDown, true); EXPECT_EQ(sel(), "000011000000"); EXPECT_EQ(anchor(), 4); EXPECT_EQ(caret(), 5);
    key(kVkUp); EXPECT_EQ(sel(), "000010000000");
    key(kVkSpace); EXPECT_EQ(sel(), "000010000000");
    EXPECT_EQ(take_notes(), (std::vector<u32>{1, 1, 1, 1}));
    (void)call(kWmChar, 'c', 1); EXPECT_EQ(sel(), "000100000000"); EXPECT_EQ(caret(), 3);
}

INSTANTIATE_TEST_SUITE_P(Bitness, ListBoxSelection, ::testing::Bool(),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });
