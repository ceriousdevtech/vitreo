// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_statusbar_control.cpp
/// @brief msctls_statusbar32 class procedure through SendMessageW, both bitnesses.
///
/// Expected values come from Learn ("Status Bar Reference": SB_SETTEXT's
/// wParam packing, SB_GETTEXT / SB_GETTEXTLENGTH's MAKELONG(length, type)
/// and the owner-drawn 32-bit value, the 256-part limit, SB_SIMPLEID and
/// simple mode, SBN_SIMPLEMODECHANGE, SB_SETICON / SB_GETICON with -1,
/// SB_SETBKCOLOR's previous colour, NMMOUSE.dwItemSpec, and "About Status
/// Bars": WM_SETTEXT / WM_GETTEXT act on part 0, owner-drawn parts get
/// WM_DRAWITEM with itemID = part, itemData = SB_SETTEXT's lParam) and from
/// comctl_bars_probe (the window text is part 0, type 0). Geometry Learn
/// leaves open (borders, height) is pending an oracle measurement and is not
/// asserted.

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
using namespace vitreo::winapi::sb;

namespace {

constexpr u32 WM_NOTIFY = 0x4E, WM_DRAWITEM = 0x2B, WM_PRINTCLIENT = 0x318, WM_SETTEXT = 0x0C,
              WM_GETTEXT = 0x0D, WM_GETTEXTLENGTH = 0x0E, WM_LBUTTONUP = 0x202, WM_RBUTTONDBLCLK = 0x206;
constexpr u64 kParentProc = 0x401000;

struct Seen {
    HWND hwnd;
    u32 msg;
    i32 code;
    i64 item;
    u32 item_id;
    u64 item_data;
};

class StatusBarControlTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr DATA = 0x10000, STACK = 0x80000;
    static constexpr GuestAddr TEXT = DATA, BUF = DATA + 0x400, ARR = DATA + 0x800, RECTP = DATA + 0xC00;

    void SetUp() override {
        ASSERT_TRUE(memory.map_region(DATA, 0x10000, MemoryProtection::ReadWrite).is_ok());
        ASSERT_TRUE(memory.map_region(STACK, 0x4000, MemoryProtection::ReadWrite).is_ok());
        if (x64()) cpu.init_long_mode(); else cpu.init_protected_mode();
        cpu.gpr.rsp = STACK + 0x2000;
        marshaler.attach_cpu(cpu);
        gdi.set_guest_memory(&memory);
        msm.set_gdi_manager(&gdi);
        msm.set_wndproc_callback([this](HWND h, u32 msg, u64, u64 lp, u64) -> u64 {
            Seen s{h, msg, 0, 0, 0, 0};
            if (msg == WM_NOTIFY) {
                s.code = static_cast<i32>(memory.read_u32(lp + (x64() ? 16 : 8)).value());
                if (s.code != SBN_SIMPLEMODECHANGE)
                    s.item = x64() ? static_cast<i64>(memory.read_u64(lp + 24).value())
                                   : static_cast<i32>(memory.read_u32(lp + 12).value());
            }
            if (msg == WM_DRAWITEM) {
                s.item_id = memory.read_u32(lp + 8).value();
                s.item_data = x64() ? memory.read_u64(lp + 56).value() : memory.read_u32(lp + 44).value();
            }
            seen.push_back(s);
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

    HWND make_status(const std::wstring& text = L"") {
        WindowData d;
        d.class_name = L"msctls_statusbar32";
        d.style = 0x50000000;
        d.parent = parent;
        d.ctrl_id = 91;
        d.visible = true;
        d.title = text;
        d.rect = {0, 458, 640, 480};
        d.client_rect = {0, 0, 640, 22};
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
    u64 set_text(HWND h, u32 part, u32 type, const std::u16string& s) {
        write_text(TEXT, s);
        return send(h, SB_SETTEXTW, part | type, TEXT);
    }
    std::vector<i32> parts(HWND h) {
        const u32 n = static_cast<u32>(send(h, SB_GETPARTS, 256, ARR));
        std::vector<i32> out;
        for (u32 i = 0; i < n; ++i) out.push_back(static_cast<i32>(memory.read_u32(ARR + 4 * i).value()));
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
};

INSTANTIATE_TEST_SUITE_P(Bitness, StatusBarControlTest, ::testing::Values(false, true),
                         [](const auto& info) { return info.param ? "x64" : "x86"; });

} // namespace

TEST_P(StatusBarControlTest, WindowTextIsPartZero) {
    const HWND h = make_status(L"Ready");
    EXPECT_EQ(send(h, SB_GETPARTS, 0, 0), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTLENGTHW, 0, 0), 5u);  // MAKELONG(5, 0)
    EXPECT_EQ(send(h, SB_GETTEXTW, 0, BUF), 5u);
    EXPECT_EQ(read_text(BUF), u"Ready");
    // WM_SETTEXT / WM_GETTEXT(LENGTH) act on part 0 with type 0.
    write_text(TEXT, u"Playing");
    EXPECT_EQ(send(h, WM_SETTEXT, 0, TEXT), 1u);
    EXPECT_EQ(send(h, WM_GETTEXTLENGTH, 0, 0), 7u);
    EXPECT_EQ(send(h, WM_GETTEXT, 4, BUF), 3u);
    EXPECT_EQ(read_text(BUF), u"Pla");
    EXPECT_EQ(send(h, SB_GETTEXTW, 0, BUF), 7u);
}

TEST_P(StatusBarControlTest, PartsAndTextEncoding) {
    const HWND h = make_status();
    const i32 edges[3] = {100, 250, -1};
    for (u32 i = 0; i < 3; ++i) (void)memory.write_u32(ARR + 4 * i, static_cast<u32>(edges[i]));
    EXPECT_EQ(send(h, SB_SETPARTS, 3, ARR), 1u);
    EXPECT_EQ(parts(h), (std::vector<i32>{100, 250, -1}));
    EXPECT_EQ(send(h, SB_SETPARTS, 257, ARR), 0u);  // "cannot be greater than 256"
    EXPECT_EQ(send(h, SB_GETPARTS, 1, ARR), 3u);    // the count is always returned
    // HIBYTE(LOWORD(wParam)) is the type, HIWORD(wParam) ignored.
    EXPECT_EQ(set_text(h, 1, SBT_POPOUT | 0xABCD0000u, u"44.1 kHz"), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTLENGTHW, 1, 0), (static_cast<u64>(SBT_POPOUT) << 16) | 8u);
    EXPECT_EQ(send(h, SB_GETTEXTW, 1, BUF), (static_cast<u64>(SBT_POPOUT) << 16) | 8u);
    EXPECT_EQ(read_text(BUF), u"44.1 kHz");
    EXPECT_EQ(set_text(h, 2, SBT_NOBORDERS | SBT_RTLREADING, u"x"), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTLENGTHW, 2, 0), (static_cast<u64>(SBT_NOBORDERS | SBT_RTLREADING) << 16) | 1u);
    EXPECT_EQ(set_text(h, 3, 0, u"out of range"), 0u);
    // A smaller split keeps the text of the parts that remain.
    EXPECT_EQ(send(h, SB_SETPARTS, 2, ARR), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTW, 1, BUF) & 0xFFFF, 8u);
}

TEST_P(StatusBarControlTest, OwnerDrawnPartsAndSimpleMode) {
    const HWND h = make_status();
    // SBT_OWNERDRAW: lParam is a 32-bit value SB_GETTEXT returns.
    EXPECT_EQ(send(h, SB_SETTEXTW, 0 | SBT_OWNERDRAW, 0x12345678u), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTW, 0, BUF), 0x12345678u);
    EXPECT_EQ(send(h, SB_GETTEXTLENGTHW, 0, 0) >> 16, SBT_OWNERDRAW);
    // Simple mode: SBT_OWNERDRAW is not supported there.
    EXPECT_EQ(send(h, SB_ISSIMPLE, 0, 0), 0u);
    EXPECT_EQ(send(h, SB_SETTEXTW, SB_SIMPLEID | SBT_OWNERDRAW, 1), 0u);
    seen.clear();
    (void)send(h, SB_SIMPLE, 1, 0);
    EXPECT_EQ(send(h, SB_ISSIMPLE, 0, 0), 1u);
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].msg, WM_NOTIFY);
    EXPECT_EQ(seen[0].code, SBN_SIMPLEMODECHANGE);
    // The simple text is kept apart from the parts' text.
    EXPECT_EQ(set_text(h, SB_SIMPLEID, 0, u"Loading"), 1u);
    EXPECT_EQ(send(h, SB_GETTEXTW, SB_SIMPLEID, BUF), 7u);
    EXPECT_EQ(send(h, SB_GETTEXTW, 0, BUF), 0x12345678u);
    seen.clear();
    (void)send(h, SB_SIMPLE, 0, 0);
    EXPECT_EQ(send(h, SB_ISSIMPLE, 0, 0), 0u);
    ASSERT_EQ(seen.size(), 1u);
}

TEST_P(StatusBarControlTest, IconsColorsAndUnicodeFormat) {
    const HWND h = make_status();
    EXPECT_EQ(send(h, SB_SETICON, 0, 0x1234), 1u);
    EXPECT_EQ(send(h, SB_GETICON, 0, 0), 0x1234u);
    EXPECT_EQ(send(h, SB_SETICON, x64() ? ~0ull : 0xFFFFFFFFull, 0x5678), 1u);  // -1: the simple part
    EXPECT_EQ(send(h, SB_GETICON, x64() ? ~0ull : 0xFFFFFFFFull, 0), 0x5678u);
    EXPECT_EQ(send(h, SB_SETICON, 5, 0x1), 0u);
    EXPECT_EQ(send(h, SB_SETICON, 0, 0), 1u);  // NULL removes it
    EXPECT_EQ(send(h, SB_GETICON, 0, 0), 0u);
    EXPECT_EQ(send(h, SB_SETBKCOLOR, 0, 0x00112233), CLR_DEFAULT);
    EXPECT_EQ(send(h, SB_SETBKCOLOR, 0, CLR_DEFAULT), 0x00112233u);
    EXPECT_EQ(send(h, CCM_SETUNICODEFORMAT, 0, 0), 1u);
    EXPECT_EQ(send(h, CCM_GETUNICODEFORMAT, 0, 0), 0u);
    // SB_SETTIPTEXT / SB_GETTIPTEXT: wParam LOWORD part, HIWORD buffer size.
    write_text(TEXT, u"Volume");
    (void)send(h, SB_SETTIPTEXTW, 0, TEXT);
    (void)send(h, SB_GETTIPTEXTW, (4u << 16) | 0u, BUF);
    EXPECT_EQ(read_text(BUF), u"Vol");
}

TEST_P(StatusBarControlTest, ClicksReportThePartAndOwnerDrawSendsDrawItem) {
    const HWND h = make_status();
    const i32 edges[2] = {100, -1};
    for (u32 i = 0; i < 2; ++i) (void)memory.write_u32(ARR + 4 * i, static_cast<u32>(edges[i]));
    ASSERT_EQ(send(h, SB_SETPARTS, 2, ARR), 1u);
    seen.clear();
    (void)send(h, WM_LBUTTONUP, 0, pt(150, 10));
    (void)send(h, WM_RBUTTONDBLCLK, 0, pt(20, 10));
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[0].code, NM_CLICK);
    EXPECT_EQ(seen[0].item, 1);
    EXPECT_EQ(seen[1].code, NM_RDBLCLK);
    EXPECT_EQ(seen[1].item, 0);
    // WM_DRAWITEM: itemID = the part, itemData = SB_SETTEXT's lParam.
    ASSERT_EQ(send(h, SB_SETTEXTW, 1 | SBT_OWNERDRAW, 0xBEEF), 1u);
    const u32 dc = gdi.create_compatible_dc(0);
    const u32 bmp = gdi.create_compatible_bitmap(dc, 640, 22);
    (void)gdi.select_object(dc, bmp);
    seen.clear();
    (void)send(h, WM_PRINTCLIENT, dc, 4);
    std::vector<Seen> draws;
    for (const auto& s : seen) if (s.msg == WM_DRAWITEM) draws.push_back(s);
    ASSERT_EQ(draws.size(), 1u);
    EXPECT_EQ(draws[0].hwnd, parent);
    EXPECT_EQ(draws[0].item_id, 1u);
    EXPECT_EQ(draws[0].item_data, 0xBEEFu);
}
