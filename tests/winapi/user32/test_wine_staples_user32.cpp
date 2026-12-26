// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_wine_staples_user32.cpp
/// @brief GetClipboardOwner / GetClipboardViewer / GetOpenClipboardWindow,
///        ScrollWindowEx / ScrollWindow, GetScrollBarInfo, GetMenuBarInfo,
///        CreateIcon, CharPrevExA and mouse_event.
///
/// Expected values are lines of tests/oracle_data/wine_staples_ui_probe
/// {32,64}.expected (tools/oracle_probe/wine_staples_ui_probe.c, Windows 11;
/// the two files agree on every line used here except the MENUBARINFO size).

#include "user32_ext_thunk_harness.hpp"

#include <winapi/user32/painting/painting.hpp>
#include <winapi/user32/windows/nc_metrics.hpp>
#include <winapi/user32/resources/resources.hpp>
#include <winapi/user32/resources/icon_planes.hpp>
#include <winapi/kernel32/memory/global_local.hpp>
#include <winapi/system/ntdll/vm/memory.hpp>

#include <array>
#include <vector>

namespace {

constexpr u32 kSwInvalidate = 0x2, kSwErase = 0x4, kSwScrollChildren = 0x1;
constexpr u64 kBogusHwndValue = 0x1234;

class WineStaplesUser32Test : public User32ExtThunkTest {
protected:
    void SetUp() override {
        User32ExtThunkTest::SetUp();
        cpu_.mode = cpu::CpuMode::Long;
        gdi_.set_guest_memory(&memory_);
        gdi_.set_hwnd_manager(&hwnd_mgr_);
        paint_ = std::make_unique<PaintingManager>(&hwnd_mgr_);
        paint_->set_gdi_manager(&gdi_);
        msgsend_ = std::make_unique<MessageSendManager>(hwnd_mgr_, queue_, bridge_);
        msgsend_->set_wndproc_callback([this](HWND hwnd, u32 msg, u64 w, u64 l, u64) -> u64 {
            seen_.push_back({hwnd, msg});
            if (msg == 0x00EB) {  // SBM_GETSCROLLBARINFO
                sbm_lparam_ = l;
                return 77;
            }
            (void)w;
            return 0;
        });
        mgr_->set_message_send_manager(msgsend_.get());
        mgr_->set_painting_manager(paint_.get());
        mgr_->set_gdi_manager(&gdi_);
        (void)memory_.map_region(GdiManager::GDI_DIB_SCRATCH_BASE, GdiManager::GDI_DIB_SCRATCH_SIZE,
                                 MemoryProtection::ReadWrite);
    }

    /// Call an x64 thunk; @p stack are the arguments from index 4 on.
    u64 call(const std::string& name, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0,
             std::vector<u64> stack = {}) {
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
    /// Call an x86 stdcall thunk with @p args on the stack.
    u32 call32(const std::string& name, std::vector<u32> args) {
        cpu_.mode = cpu::CpuMode::Protected;
        for (usize i = 0; i < args.size(); ++i) (void)memory_.write_u32(cpu_.gpr.rsp + 4 + 4 * i, args[i]);
        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        find_export(name).handler(m);
        cpu_.mode = cpu::CpuMode::Long;
        return static_cast<u32>(cpu_.gpr.rax);
    }

    HWND make_window(u32 style, windowing::Rect rect, windowing::Rect client, HWND parent = HWND_DESKTOP,
                     windowing::Point offset = {8, 31}) {
        WindowData data{};
        data.parent = parent;
        data.style = style;
        data.rect = rect;
        data.client_rect = client;
        data.client_offset = offset;
        data.visible = true;
        data.wndproc = 0x401000;
        data.owner_thread_id = ThreadManager::get_current_thread_id_static();
        return hwnd_mgr_.create(data);
    }

    void seed() { set_last_error(0xDEAD); }
    std::vector<std::array<i32, 4>> region_rects(Handle rgn) {
        ClipRect r{};
        EXPECT_TRUE(gdi_.get_region_rect(rgn, r));
        return r.parts();
    }

    HandleTable handles_;
    GdiManager gdi_{handles_};
    std::unique_ptr<PaintingManager> paint_;
    std::unique_ptr<MessageSendManager> msgsend_;
    std::vector<std::pair<HWND, u32>> seen_;
    u64 sbm_lparam_ = 0;
};

// -----------------------------------------------------------------------------
// Clipboard queries
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, ClipboardOwnerViewerAndOpenWindowFollowTheClipboardState) {
    VirtualMemoryManager vmm(memory_);
    HeapManager heap(vmm, memory_, handles_);
    GlobalLocalManager globals(heap);
    mgr_->set_global_local_manager(&globals);
    const HWND a = make_window(WS::VISIBLE, {0, 0, 100, 100}, {0, 0, 84, 61});
    const HWND b = make_window(WS::VISIBLE, {0, 0, 100, 100}, {0, 0, 84, 61});
    for (const char* name : {"GetClipboardOwner", "GetClipboardViewer", "GetOpenClipboardWindow"}) {
        EXPECT_EQ(find_export(name).stdcall_bytes, 0u) << name;
    }
    // after_open_a: owner unchanged, open=a; after_empty owner=a; the last
    // error is never touched (eo/ev/ew = dead).
    ASSERT_EQ(call("OpenClipboard", a), 1u);
    seed();
    EXPECT_EQ(call("GetOpenClipboardWindow"), a);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    ASSERT_EQ(call("EmptyClipboard"), 1u);
    seed();
    EXPECT_EQ(call("GetClipboardOwner"), a);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    ASSERT_EQ(call("CloseClipboard"), 1u);
    EXPECT_EQ(call("GetOpenClipboardWindow"), 0u);       // after_close open=null
    EXPECT_EQ(call("GetClipboardOwner"), a);              // after_close owner=a
    // after_open_null open=null; after_empty_null owner=null
    ASSERT_EQ(call("OpenClipboard", 0), 1u);
    EXPECT_EQ(call("GetOpenClipboardWindow"), 0u);
    ASSERT_EQ(call("EmptyClipboard"), 1u);
    EXPECT_EQ(call("GetClipboardOwner"), 0u);
    ASSERT_EQ(call("CloseClipboard"), 1u);
    // owned_by_b, then after_destroy_b owner=null
    ASSERT_EQ(call("OpenClipboard", b), 1u);
    ASSERT_EQ(call("EmptyClipboard"), 1u);
    ASSERT_EQ(call("CloseClipboard"), 1u);
    EXPECT_EQ(call("GetClipboardOwner"), b);
    hwnd_mgr_.destroy(b);
    EXPECT_EQ(call("GetClipboardOwner"), 0u);
    // viewer_a, viewer_c (the head), after_change_c, after_destroy_a
    EXPECT_EQ(call("GetClipboardViewer"), 0u);
    (void)call("SetClipboardViewer", a);
    EXPECT_EQ(call("GetClipboardViewer"), a);
    const HWND c = make_window(WS::VISIBLE, {0, 0, 100, 100}, {0, 0, 84, 61});
    EXPECT_EQ(call("SetClipboardViewer", c), a);
    EXPECT_EQ(call("GetClipboardViewer"), c);
    EXPECT_EQ(call("ChangeClipboardChain", c, a), 1u);
    EXPECT_EQ(call("GetClipboardViewer"), a);
    hwnd_mgr_.destroy(a);
    EXPECT_EQ(call("GetClipboardViewer"), 0u);
}

// -----------------------------------------------------------------------------
// ScrollWindowEx / ScrollWindow
// -----------------------------------------------------------------------------

class ScrollWindowTest : public WineStaplesUser32Test {
protected:
    static constexpr GuestAddr kRect = BUF_ADDR + 0x100;
    static constexpr GuestAddr kRect2 = BUF_ADDR + 0x120;
    static constexpr GuestAddr kOut = BUF_ADDR + 0x140;

    void SetUp() override {
        WineStaplesUser32Test::SetUp();
        // "client rect=0,0,200,200"
        hwnd_ = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW, {50, 50, 266, 281}, {0, 0, 200, 200});
        pattern();
    }
    /// The probe's pattern: row y is RGB(y, 0x40, 0x80), column 100 green.
    void pattern() {
        const Handle dc = gdi_.get_dc(hwnd_);
        for (i32 y = 0; y < 200; ++y) gdi_.fill_rect_gdi(dc, 0, y, 200, y + 1, 0x00804000u | static_cast<u32>(y));
        gdi_.fill_rect_gdi(dc, 100, 0, 101, 200, 0x0000FF00u);
        (void)gdi_.release_dc(hwnd_, dc);
        (void)paint_->validate_rect(hwnd_, nullptr);
    }
    u32 pixel(i32 x, i32 y) {
        const Handle dc = gdi_.get_dc(hwnd_);
        const u32 v = gdi_.get_pixel(dc, x, y) & 0xFFFFFFu;
        (void)gdi_.release_dc(hwnd_, dc);
        return v;
    }
    void put_rect(GuestAddr at, i32 l, i32 t, i32 r, i32 b) {
        const std::array<i32, 4> v{l, t, r, b};
        (void)memory_.write_bytes(at, reinterpret_cast<const u8*>(v.data()), 16);
    }
    std::array<i32, 4> get_rect(GuestAddr at) {
        std::array<i32, 4> v{};
        (void)memory_.read_bytes(at, reinterpret_cast<u8*>(v.data()), 16);
        return v;
    }
    i32 swe(i32 dx, i32 dy, GuestAddr scroll, GuestAddr clip, Handle rgn, u32 flags) {
        return static_cast<i32>(call("ScrollWindowEx", hwnd_, static_cast<u32>(dx), static_cast<u32>(dy),
                                     scroll, {clip, rgn, kOut, flags}));
    }
    std::vector<std::array<i32, 4>> update_region() {
        ClipRect r{};
        (void)paint_->get_update_region(hwnd_, r, false);
        return r.parts();
    }
    HWND hwnd_ = 0;
};

TEST_F(ScrollWindowTest, BadWindowAndRegionFailLikeWindows) {
    EXPECT_EQ(find_export("ScrollWindowEx").stdcall_bytes, 32u);
    seed();
    EXPECT_EQ(call("ScrollWindowEx", kBogusHwndValue, 0, static_cast<u32>(-10), 0, {0, 0, kOut, kSwInvalidate}), 0u);
    EXPECT_EQ(get_last_error(), 0x578u);  // bad_hwnd
    seed();
    EXPECT_EQ(call("ScrollWindowEx", 0, 0, static_cast<u32>(-10), 0, {0, 0, kOut, kSwInvalidate}), 0u);
    EXPECT_EQ(get_last_error(), 0x578u);  // null_hwnd
    seed();
    EXPECT_EQ(swe(0, -10, 0, 0, 0x1234, kSwInvalidate), 0);
    EXPECT_EQ(get_last_error(), 6u);  // bad_hrgn
    seed();
    EXPECT_EQ(call("ScrollWindow", kBogusHwndValue, 0, 10, 0, {0}), 0u);
    EXPECT_EQ(get_last_error(), 0x578u);  // scrollwindow_bad
}

TEST_F(ScrollWindowTest, MovesPixelsAndReportsTheExposedRegionWithoutInvalidating) {
    // up10_noflags ret=2 rc=0,190,200,200 rgn=[0,190,200,200]; upd=1;
    // pixels: (0,0)=80400a (row 10), (0,189)=8040c7, (0,190) keeps 8040be.
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    seed();
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, 0), 2);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 190, 200, 200}));
    EXPECT_EQ(region_rects(rgn), (std::vector<std::array<i32, 4>>{{0, 190, 200, 200}}));
    EXPECT_TRUE(update_region().empty());
    EXPECT_EQ(pixel(0, 0), 0x80400Au);
    EXPECT_EQ(pixel(5, 5), 0x80400Fu);
    EXPECT_EQ(pixel(0, 189), 0x8040C7u);
    EXPECT_EQ(pixel(0, 190), 0x8040BEu);
    EXPECT_EQ(pixel(100, 50), 0x00FF00u);
}

TEST_F(ScrollWindowTest, InvalidateEraseDiagonalRectsAndClips) {
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    // down10_inval ret=2 rc=0,0,200,10, upd [0,0,200,10]; (0,89)=80404f
    EXPECT_EQ(swe(0, 10, 0, 0, rgn, kSwInvalidate), 2);
    EXPECT_EQ(update_region(), (std::vector<std::array<i32, 4>>{{0, 0, 200, 10}}));
    EXPECT_EQ(pixel(0, 89), 0x80404Fu);
    // erase_only: region reported, nothing invalidated
    pattern();
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, kSwErase), 2);
    EXPECT_TRUE(update_region().empty());
    // right10_inval_erase: invalidated for erasing, no WM_ERASEBKGND yet
    pattern();
    seen_.clear();
    EXPECT_EQ(swe(10, 0, 0, 0, rgn, kSwInvalidate | kSwErase), 2);
    EXPECT_EQ(update_region(), (std::vector<std::array<i32, 4>>{{0, 0, 10, 200}}));
    for (const auto& [hwnd, msg] : seen_) EXPECT_NE(msg, 0x0014u);
    // diag_inval ret=3 rc=0,0,200,200 rgn [0,0,10,190][0,190,200,200];
    // (110,50)=00ff00 (the column moved right by 10)
    pattern();
    EXPECT_EQ(swe(10, -10, 0, 0, rgn, kSwInvalidate), 3);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 0, 200, 200}));
    EXPECT_EQ(region_rects(rgn), (std::vector<std::array<i32, 4>>{{0, 0, 10, 190}, {0, 190, 200, 200}}));
    EXPECT_EQ(pixel(110, 50), 0x00FF00u);
    EXPECT_EQ(pixel(100, 50), 0x80403Cu);
    // rect_inval: sr 20,20,120,120 dy -10 -> [20,110,120,120]; outside unchanged
    pattern();
    put_rect(kRect, 20, 20, 120, 120);
    EXPECT_EQ(swe(0, -10, kRect, 0, rgn, kSwInvalidate), 2);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{20, 110, 120, 120}));
    EXPECT_EQ(pixel(0, 89), 0x804059u);
    EXPECT_EQ(pixel(90, 50), 0x80403Cu);
    // clip_inval: clip 0,0,200,100 dy +10 -> [0,0,200,10]; (0,189)=8040bd unchanged
    pattern();
    put_rect(kRect2, 0, 0, 200, 100);
    EXPECT_EQ(swe(0, 10, 0, kRect2, rgn, kSwInvalidate), 2);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 0, 200, 10}));
    EXPECT_EQ(pixel(0, 89), 0x80404Fu);
    EXPECT_EQ(pixel(0, 189), 0x8040BDu);
    // rect_clip_inval -> [20,20,120,30]
    pattern();
    EXPECT_EQ(swe(0, 10, kRect, kRect2, rgn, kSwInvalidate), 2);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{20, 20, 120, 30}));
    // rect_outside / rect_empty / rect_inverted / zero_delta: NULLREGION, rc 0
    for (const auto& r : std::vector<std::array<i32, 4>>{{300, 300, 400, 400}, {50, 50, 50, 80}, {120, 120, 20, 20}}) {
        pattern();
        put_rect(kRect, r[0], r[1], r[2], r[3]);
        EXPECT_EQ(swe(0, 10, kRect, 0, rgn, kSwInvalidate), 1);
        EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 0, 0, 0}));
    }
    EXPECT_EQ(swe(0, 0, 0, 0, rgn, kSwInvalidate), 1);
    // huge_delta -> the whole client
    pattern();
    EXPECT_EQ(swe(0, -300, 0, 0, rgn, kSwInvalidate), 2);
    EXPECT_EQ(update_region(), (std::vector<std::array<i32, 4>>{{0, 0, 200, 200}}));
    // unknown_flag / unknown_flag_hi: ignored
    pattern();
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, 0x80 | kSwInvalidate), 2);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 190, 200, 200}));
}

TEST_F(ScrollWindowTest, PendingUpdateRegionIsCountedAtBothPlaces) {
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    // pre_inval_noflags ret=3 rgn [10,40,40,60][0,190,200,200]; upd stays [10,50,40,60]
    winapi::user32::Rect pending{10, 50, 40, 60};
    (void)paint_->invalidate_rect(hwnd_, &pending, false);
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, 0), 3);
    EXPECT_EQ(region_rects(rgn), (std::vector<std::array<i32, 4>>{{10, 40, 40, 60}, {0, 190, 200, 200}}));
    EXPECT_EQ(update_region(), (std::vector<std::array<i32, 4>>{{10, 50, 40, 60}}));
    // pre_inval_rect ret=3 rgn [20,40,40,60][20,110,120,120];
    // upd [20,40,40,50][10,50,40,60][20,110,120,120]
    pattern();
    (void)paint_->invalidate_rect(hwnd_, &pending, false);
    put_rect(kRect, 20, 20, 120, 120);
    EXPECT_EQ(swe(0, -10, kRect, 0, rgn, kSwInvalidate), 3);
    EXPECT_EQ(region_rects(rgn), (std::vector<std::array<i32, 4>>{{20, 40, 40, 60}, {20, 110, 120, 120}}));
    EXPECT_EQ(update_region(),
              (std::vector<std::array<i32, 4>>{{20, 40, 40, 50}, {10, 50, 40, 60}, {20, 110, 120, 120}}));
}

TEST_F(ScrollWindowTest, ChildrenAndCaretMoveOnlyWithScrollChildren) {
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    const HWND in = make_window(WS::CHILD | WS::VISIBLE, {30, 30, 50, 50}, {0, 0, 20, 20}, hwnd_, {0, 0});
    const HWND part = make_window(WS::CHILD | WS::VISIBLE, {110, 110, 150, 150}, {0, 0, 40, 40}, hwnd_, {0, 0});
    const HWND out = make_window(WS::CHILD | WS::VISIBLE, {150, 10, 170, 30}, {0, 0, 20, 20}, hwnd_, {0, 0});
    put_rect(kRect, 20, 20, 120, 120);
    // children_noflag: nothing moves
    EXPECT_EQ(swe(0, -10, kRect, 0, rgn, kSwInvalidate), 2);
    EXPECT_EQ(hwnd_mgr_.find(in)->rect.top, 30);
    // children_scroll: in (30,20), part (110,100), out stays (150,10)
    pattern();
    EXPECT_EQ(swe(0, -10, kRect, 0, rgn, kSwInvalidate | kSwScrollChildren), 2);
    EXPECT_EQ(hwnd_mgr_.find(in)->rect.top, 20);
    EXPECT_EQ(hwnd_mgr_.find(part)->rect.top, 100);
    EXPECT_EQ(hwnd_mgr_.find(out)->rect.top, 10);
    // children_scroll_clip: a clip rectangle does not limit the children
    pattern();
    put_rect(kRect2, 0, 0, 200, 100);
    EXPECT_EQ(swe(5, 5, 0, kRect2, rgn, kSwInvalidate | kSwScrollChildren), 3);
    EXPECT_EQ(hwnd_mgr_.find(out)->rect.left, 155);
    EXPECT_EQ(hwnd_mgr_.find(out)->rect.top, 15);
    // scrollwindow_rect: ScrollWindow with lpRect moves no child;
    // scrollwindow_null moves them all
    EXPECT_EQ(call("ScrollWindow", hwnd_, 0, 10, kRect, {0}), 1u);
    EXPECT_EQ(hwnd_mgr_.find(in)->rect.top, 25);
    EXPECT_EQ(call("ScrollWindow", hwnd_, 0, static_cast<u32>(-10), 0, {0}), 1u);
    EXPECT_EQ(hwnd_mgr_.find(in)->rect.top, 15);
    EXPECT_EQ(hwnd_mgr_.find(out)->rect.top, 5);
}

TEST_F(ScrollWindowTest, ClipChildrenInvalidatesWhereChildPixelsLand) {
    // clipchildren_inval ret=3 rgn [30,20,50,30][0,190,200,200]
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    hwnd_mgr_.find(hwnd_)->style |= WS::CLIPCHILDREN;
    (void)make_window(WS::CHILD | WS::VISIBLE, {30, 30, 50, 50}, {0, 0, 20, 20}, hwnd_, {0, 0});
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, kSwInvalidate), 3);
    EXPECT_EQ(region_rects(rgn), (std::vector<std::array<i32, 4>>{{30, 20, 50, 30}, {0, 190, 200, 200}}));
}

TEST_F(ScrollWindowTest, HiddenWindowScrollsNothing) {
    // hidden_inval ret=1 rc=0,0,0,0
    const Handle rgn = gdi_.create_rect_rgn(0, 0, 0, 0);
    hwnd_mgr_.find(hwnd_)->visible = false;
    hwnd_mgr_.find(hwnd_)->style &= ~WS::VISIBLE;
    EXPECT_EQ(swe(0, -10, 0, 0, rgn, kSwInvalidate), 1);
    EXPECT_EQ(get_rect(kOut), (std::array<i32, 4>{0, 0, 0, 0}));
}

// -----------------------------------------------------------------------------
// GetScrollBarInfo
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, ScrollBarInfoMatchesTheMeasuredGeometryAndStates) {
    // sbwin w=216 h=189 cw=183 ch=133 cx=8 cy=31, at (40,40)
    const HWND h = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW | WS::VSCROLL | WS::HSCROLL,
                               {40, 40, 256, 229}, {0, 0, 183, 133});
    constexpr GuestAddr info = BUF_ADDR + 0x400, si = BUF_ADDR + 0x500;
    const auto get = [&](i32 id) {
        std::vector<u8> fill(60, 0xCC);
        (void)memory_.write_bytes(info, fill.data(), fill.size());
        (void)memory_.write_u32(info, 60);
        return call("GetScrollBarInfo", h, static_cast<u32>(id), info);
    };
    const auto field = [&](u32 index) { return static_cast<i32>(memory_.read_u32(info + 4 * index).value()); };
    const auto set_range = [&](i32 mn, i32 mx, u32 page, i32 pos) {
        const std::array<u32, 7> v{28, 0x17, static_cast<u32>(mn), static_cast<u32>(mx), page, static_cast<u32>(pos), 0};
        (void)memory_.write_bytes(si, reinterpret_cast<const u8*>(v.data()), 28);
        (void)call("SetScrollInfo", h, 1, si, 1);
    };
    EXPECT_EQ(find_export("GetScrollBarInfo").stdcall_bytes, 12u);
    // default_v: rc(win)=191,31,208,164 line=17 ttop=17 tbot=34 st[2]=8000
    seed();
    ASSERT_EQ(get(-5), 1u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(field(1) - 40, 191);
    EXPECT_EQ(field(2) - 40, 31);
    EXPECT_EQ(field(3) - 40, 208);
    EXPECT_EQ(field(4) - 40, 164);
    EXPECT_EQ(field(5), 17);
    EXPECT_EQ(field(6), 17);
    EXPECT_EQ(field(7), 34);
    EXPECT_EQ(field(8), 0);
    EXPECT_EQ(static_cast<u32>(field(11)), 0x8000u);
    // default_h: rc(win)=8,164,191,181
    ASSERT_EQ(get(-6), 1u);
    EXPECT_EQ(field(1) - 40, 8);
    EXPECT_EQ(field(2) - 40, 164);
    EXPECT_EQ(field(3) - 40, 191);
    EXPECT_EQ(field(4) - 40, 181);
    // v_pos0 17..27 st[2]=8000; v_pos45 62..72; v_pos90 106..116 st[4]=8000;
    // v_page0 (page 0, pos 50) 58..75
    set_range(0, 99, 10, 0);
    ASSERT_EQ(get(-5), 1u);
    EXPECT_EQ(field(6), 17);
    EXPECT_EQ(field(7), 27);
    EXPECT_EQ(static_cast<u32>(field(11)), 0x8000u);
    set_range(0, 99, 10, 45);
    ASSERT_EQ(get(-5), 1u);
    EXPECT_EQ(field(6), 62);
    EXPECT_EQ(field(7), 72);
    EXPECT_EQ(static_cast<u32>(field(11)), 0u);
    set_range(0, 99, 10, 90);
    ASSERT_EQ(get(-5), 1u);
    EXPECT_EQ(field(6), 106);
    EXPECT_EQ(field(7), 116);
    EXPECT_EQ(static_cast<u32>(field(13)), 0x8000u);
    set_range(0, 99, 0, 50);
    ASSERT_EQ(get(-5), 1u);
    EXPECT_EQ(field(6), 58);
    EXPECT_EQ(field(7), 75);
    // objid_client: SBM_GETSCROLLBARINFO's result, psbi as lParam
    EXPECT_EQ(get(-4), 77u);
    EXPECT_EQ(sbm_lparam_, info);
    // objid_window / objid_menu / objid_5 / cb_* -> 87; null_psbi -> 998;
    // bad_hwnd / null_hwnd -> 1400; nothing written on failure
    for (const i32 id : {-1 - 0, -3, 5}) {
        seed();
        EXPECT_EQ(get(id == -1 ? 0 : id), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        EXPECT_EQ(memory_.read_u32(info + 4).value(), 0xCCCCCCCCu);
    }
    for (const u32 cb : {0u, 56u, 64u}) {
        (void)memory_.write_u32(info, cb);
        seed();
        EXPECT_EQ(call("GetScrollBarInfo", h, static_cast<u32>(-5), info), 0u);
        EXPECT_EQ(get_last_error(), 87u);
        EXPECT_EQ(memory_.read_u32(info).value(), cb);
    }
    seed();
    EXPECT_EQ(call("GetScrollBarInfo", h, static_cast<u32>(-5), 0), 0u);
    EXPECT_EQ(get_last_error(), 998u);
    seed();
    EXPECT_EQ(call("GetScrollBarInfo", 0x1234, static_cast<u32>(-5), info), 0u);
    EXPECT_EQ(get_last_error(), 1400u);
    // plain_v: a window without the bar: empty rect, st[0] INVISIBLE
    const HWND plain = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW, {40, 40, 240, 190}, {0, 0, 184, 111});
    (void)memory_.write_u32(info, 60);
    ASSERT_EQ(call("GetScrollBarInfo", plain, static_cast<u32>(-5), info), 1u);
    for (u32 i = 1; i <= 8; ++i) EXPECT_EQ(field(i), 0) << i;
    EXPECT_EQ(static_cast<u32>(field(9)), 0x8000u);
    // x86: the same 60-byte structure
    (void)memory_.write_u32(info, 60);
    EXPECT_EQ(call32("GetScrollBarInfo", {static_cast<u32>(h), static_cast<u32>(-6), static_cast<u32>(info)}), 1u);
}

// -----------------------------------------------------------------------------
// GetMenuBarInfo
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, MenuBarInfoReportsTheModelledMenuBand) {
    // mbwin w=416 h=259, client 400x200 at (8,51); menu_item_0
    // rc(win)=8,31,408,50, hmenu=bar, hwndmenu=null, flags 0
    const HWND h = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW, {60, 60, 476, 319}, {0, 0, 400, 200},
                               HWND_DESKTOP, {8, 51});
    const u32 bar = static_cast<u32>(call("CreateMenu"));
    ASSERT_NE(bar, 0u);
    constexpr GuestAddr text = BUF_ADDR + 0x600;
    (void)memory_.write_bytes(text, reinterpret_cast<const u8*>(u"&File"), 12);
    ASSERT_EQ(call("AppendMenuW", bar, 0, 101, text), 1u);
    ASSERT_EQ(call("SetMenu", h, bar), 1u);
    constexpr GuestAddr info = BUF_ADDR + 0x700;
    const auto get = [&](i32 id, i32 item) {
        std::vector<u8> fill(48, 0xCC);
        (void)memory_.write_bytes(info, fill.data(), fill.size());
        (void)memory_.write_u32(info, 48);
        return call("GetMenuBarInfo", h, static_cast<u32>(id), static_cast<u32>(item), info);
    };
    const auto i32_at = [&](u32 off) { return static_cast<i32>(memory_.read_u32(info + off).value()); };
    EXPECT_EQ(find_export("GetMenuBarInfo").stdcall_bytes, 16u);
    seed();
    ASSERT_EQ(get(-3, 0), 1u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    const windowing::Rect wr = hwnd_mgr_.find(h)->rect;
    // Windows: frame 8 + SM_CYCAPTION 23 = 31, bottom 50. Vitreo's caption
    // metric is 30 (nc_metrics.hpp, the native title bar), so the same
    // layout sits at 8 + 30 = 38 .. 57.
    constexpr i32 kTop = 8 + nc_metrics::kCaption;
    EXPECT_EQ(i32_at(4) - wr.left, 8);
    EXPECT_EQ(i32_at(8) - wr.top, kTop);
    EXPECT_EQ(i32_at(12) - wr.left, wr.width() - 8);
    EXPECT_EQ(i32_at(16) - wr.top, kTop + 19);
    EXPECT_EQ(memory_.read_u64(info + 24).value(), bar);
    EXPECT_EQ(memory_.read_u64(info + 32).value(), 0u);
    EXPECT_EQ(memory_.read_u32(info + 40).value(), 0u);
    // menu_item_1 starts at the bar's left edge, one 19-pixel row
    ASSERT_EQ(get(-3, 1), 1u);
    EXPECT_EQ(i32_at(4) - wr.left, 8);
    EXPECT_EQ(i32_at(16) - i32_at(8), 19);
    EXPECT_GT(i32_at(12) - i32_at(4), 14);  // the text plus 14
    // menu_item_6 / neg1: FALSE, error untouched, nothing written
    seed();
    EXPECT_EQ(get(-3, 2), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    EXPECT_EQ(memory_.read_u32(info + 4).value(), 0xCCCCCCCCu);
    seed();
    EXPECT_EQ(get(-3, -1), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // sysmenu_0 / _1 rc(win)=8,8,30,30; sysmenu_2 FALSE
    ASSERT_EQ(get(-1, 0), 1u);
    EXPECT_EQ(i32_at(4) - wr.left, 8);
    EXPECT_EQ(i32_at(8) - wr.top, 8);
    EXPECT_EQ(i32_at(12) - wr.left, 8 + nc_metrics::kCaption - 1);  // Windows 30 = 8 + 23 - 1
    EXPECT_EQ(i32_at(16) - wr.top, 8 + nc_metrics::kCaption - 1);
    EXPECT_NE(memory_.read_u64(info + 24).value(), 0u);
    ASSERT_EQ(get(-1, 1), 1u);
    EXPECT_EQ(get(-1, 2), 0u);
    // client_0 -> 1401; window_0 / hscroll_0 / objid_7 -> FALSE untouched
    seed();
    EXPECT_EQ(get(-4, 0), 0u);
    EXPECT_EQ(get_last_error(), 1401u);
    for (const i32 id : {0, -6, 7}) {
        seed();
        EXPECT_EQ(get(id, 0), 0u);
        EXPECT_EQ(get_last_error(), 0xDEADu);
    }
    // cb_* -> 87, null_pmbi -> 998, bad_hwnd -> 1400
    (void)memory_.write_u32(info, 44);
    seed();
    EXPECT_EQ(call("GetMenuBarInfo", h, static_cast<u32>(-3), 0, info), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    seed();
    EXPECT_EQ(call("GetMenuBarInfo", h, static_cast<u32>(-3), 0, 0), 0u);
    EXPECT_EQ(get_last_error(), 998u);
    seed();
    EXPECT_EQ(call("GetMenuBarInfo", 0x1234, static_cast<u32>(-3), 0, info), 0u);
    EXPECT_EQ(get_last_error(), 1400u);
    // x86: MENUBARINFO is 32 bytes (sizeof_mbi=32); 48 is rejected
    (void)memory_.write_u32(info, 48);
    seed();
    EXPECT_EQ(call32("GetMenuBarInfo", {static_cast<u32>(h), static_cast<u32>(-3), 0, static_cast<u32>(info)}), 0u);
    EXPECT_EQ(get_last_error(), 87u);
    (void)memory_.write_u32(info, 32);
    ASSERT_EQ(call32("GetMenuBarInfo", {static_cast<u32>(h), static_cast<u32>(-3), 0, static_cast<u32>(info)}), 1u);
    EXPECT_EQ(memory_.read_u32(info + 20).value(), bar);
    EXPECT_EQ(memory_.read_u32(info + 24).value(), 0u);
    // plain_menu_0: no menu -> FALSE untouched; child_menu_0 too
    const HWND plain = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW, {0, 0, 300, 200}, {0, 0, 284, 161});
    (void)memory_.write_u32(info, 48);
    seed();
    EXPECT_EQ(call("GetMenuBarInfo", plain, static_cast<u32>(-3), 0, info), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // tool_sysmenu_0: TRUE with an empty rectangle
    const HWND tool = make_window(WS::VISIBLE | WS::OVERLAPPEDWINDOW, {0, 0, 300, 200}, {0, 0, 284, 161});
    hwnd_mgr_.find(tool)->ex_style |= 0x80;
    ASSERT_EQ(call("GetMenuBarInfo", tool, static_cast<u32>(-1), 0, info), 1u);
    for (u32 off : {4u, 8u, 12u, 16u}) EXPECT_EQ(memory_.read_u32(info + off).value(), 0u);
}

// -----------------------------------------------------------------------------
// CreateIcon
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, CreateIconBuildsMonochromeAndColourPlanes) {
    ResourceManager resources(memory_);
    mgr_->set_resource_manager(&resources);
    constexpr GuestAddr and_bits = BUF_ADDR + 0x1000, xor_bits = BUF_ADDR + 0x2000;
    std::vector<u8> a(32 * 4, 0), x(32 * 32 * 4, 0);
    for (u32 y = 0; y < 32; ++y) { a[y * 4] = 0x30; x[y * 4] = 0x50; }
    (void)memory_.write_bytes(and_bits, a.data(), a.size());
    (void)memory_.write_bytes(xor_bits, x.data(), x.size());
    EXPECT_EQ(find_export("CreateIcon").stdcall_bytes, 28u);
    // mono32: mask 32x64, no colour, hotspot 16,16
    seed();
    const u32 mono = static_cast<u32>(call("CreateIcon", 0x400000, 32, 32, 1, {1, and_bits, xor_bits}));
    ASSERT_NE(mono, 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    auto planes = resources.icon_planes(mono);
    ASSERT_TRUE(planes.has_value());
    EXPECT_TRUE(planes->monochrome());
    EXPECT_EQ(planes->mask.size(), 32u * 64u);
    EXPECT_EQ(planes->hotspot_x, 16u);
    // pixel0 AND0 XOR0, pixel1 AND0 XOR1, pixel2 AND1 XOR0, pixel3 AND1 XOR1
    EXPECT_EQ(planes->mask[0], 0u); EXPECT_EQ(planes->mask[32 * 32 + 0], 0u);
    EXPECT_EQ(planes->mask[1], 0u); EXPECT_EQ(planes->mask[32 * 32 + 1], 1u);
    EXPECT_EQ(planes->mask[2], 1u); EXPECT_EQ(planes->mask[32 * 32 + 2], 0u);
    EXPECT_EQ(planes->mask[3], 1u); EXPECT_EQ(planes->mask[32 * 32 + 3], 1u);
    // planes0_info / bpp0_info: monochrome too
    const u32 p0 = static_cast<u32>(call("CreateIcon", 0, 16, 16, 0, {1, and_bits, xor_bits}));
    ASSERT_NE(p0, 0u);
    EXPECT_TRUE(resources.icon_planes(p0)->monochrome());
    // color32: BGRA bits with their alpha
    for (u32 i = 0; i < 32 * 32; ++i) { x[i * 4] = 0x11; x[i * 4 + 1] = 0x22; x[i * 4 + 2] = 0x33; x[i * 4 + 3] = 0x80; }
    (void)memory_.write_bytes(xor_bits, x.data(), x.size());
    const u32 c32 = static_cast<u32>(call("CreateIcon", 0, 32, 32, 1, {32, and_bits, xor_bits}));
    ASSERT_NE(c32, 0u);
    planes = resources.icon_planes(c32);
    ASSERT_FALSE(planes->monochrome());
    EXPECT_EQ(planes->color[0], 0x33u);
    EXPECT_EQ(planes->color[2], 0x11u);
    EXPECT_EQ(planes->color[3], 0x80u);
    // bpp8_draw etc.: any other depth up to 32 is an all-zero colour plane
    const u32 c8 = static_cast<u32>(call("CreateIcon", 0, 16, 16, 1, {8, and_bits, xor_bits}));
    ASSERT_NE(c8, 0u);
    planes = resources.icon_planes(c8);
    ASSERT_FALSE(planes->monochrome());
    for (u8 v : planes->color) ASSERT_EQ(v, 0u);
    EXPECT_NE(call("CreateIcon", 0, 16, 16, 2, {16, and_bits, xor_bits}), 0u);  // planes2_bpp16
    // width0 / height0 / bpp33 / planes33 / planes2_bpp32 -> 87; width_neg untouched
    for (const auto& [w, hgt, pl, bpp] : std::vector<std::array<i32, 4>>{
             {0, 16, 1, 1}, {16, 0, 1, 1}, {16, 16, 1, 33}, {16, 16, 33, 1}, {16, 16, 2, 32}}) {
        seed();
        EXPECT_EQ(call("CreateIcon", 0, static_cast<u32>(w), static_cast<u32>(hgt), static_cast<u32>(pl),
                       {static_cast<u64>(bpp), and_bits, xor_bits}), 0u);
        EXPECT_EQ(get_last_error(), 87u);
    }
    seed();
    EXPECT_EQ(call("CreateIcon", 0, static_cast<u32>(-16), 16, 1, {1, and_bits, xor_bits}), 0u);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // odd_info: 13x7 hotspot 6,3, WORD-aligned rows
    const u32 odd = static_cast<u32>(call("CreateIcon", 0, 13, 7, 1, {1, and_bits, xor_bits}));
    ASSERT_NE(odd, 0u);
    EXPECT_EQ(resources.icon_planes(odd)->hotspot_x, 6u);
    EXPECT_EQ(resources.icon_planes(odd)->hotspot_y, 3u);
}

// -----------------------------------------------------------------------------
// CharPrevExA
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, CharPrevExAStepsByTheCodePagesLeadBytes) {
    constexpr GuestAddr s = BUF_ADDR + 0x800;
    const auto prev = [&](u32 cp, const std::vector<u8>& bytes, i64 cur, u32 flags = 0) {
        (void)memory_.write_bytes(s, bytes.data(), bytes.size());
        return static_cast<i64>(call("CharPrevExA", cp, s, static_cast<u64>(static_cast<i64>(s) + cur), flags)) -
               static_cast<i64>(s);
    };
    EXPECT_EQ(find_export("CharPrevExA").stdcall_bytes, 16u);
    const std::vector<u8> sj{'a', 0x82, 0xA0, 'b', 0x81, 0x40, 'c', 0};
    // sj_cp932_0..7 off=0 0 1 1 3 4 4 6
    const std::array<i64, 8> want932{0, 0, 1, 1, 3, 4, 4, 6};
    for (i64 cur = 0; cur < 8; ++cur) EXPECT_EQ(prev(932, sj, cur), want932[cur]) << cur;
    // sj_cp1252 / cp0 / cp65001: one byte back
    for (const u32 cp : {0u, 1u, 2u, 1252u, 65001u}) {
        for (i64 cur = 1; cur < 8; ++cur) EXPECT_EQ(prev(cp, sj, cur), cur - 1) << cp << " " << cur;
    }
    // sj_cp1361: 0xA0 is a Johab lead byte: 0 0 1 2 2 4 5 6
    const std::array<i64, 8> want1361{0, 0, 1, 2, 2, 4, 5, 6};
    for (i64 cur = 0; cur < 8; ++cur) EXPECT_EQ(prev(1361, sj, cur), want1361[cur]) << cur;
    // trail3/trail4, hi3/hi4
    const std::vector<u8> trail{0x82, 0x82, 0x82, 'x', 0}, hi{0xA1, 0xA1, 0xA1, 0xA1, 0};
    EXPECT_EQ(prev(932, trail, 3), 2);
    EXPECT_EQ(prev(932, trail, 4), 2);
    EXPECT_EQ(prev(932, hi, 4), 3);
    EXPECT_EQ(prev(949, hi, 4), 2);
    EXPECT_EQ(prev(949, hi, 3), 2);
    EXPECT_EQ(prev(1361, trail, 4), 3);
    // flags1_932 / flags80_932: ignored
    EXPECT_EQ(prev(932, sj, 3, 1), 1);
    EXPECT_EQ(prev(932, sj, 3, 0x80), 1);
    // trail3_12345: unknown code page -> one byte back, ERROR_INVALID_PARAMETER
    seed();
    EXPECT_EQ(prev(12345, trail, 3), 2);
    EXPECT_EQ(get_last_error(), 87u);
    seed();
    EXPECT_EQ(prev(932, trail, 3), 2);
    EXPECT_EQ(get_last_error(), 0xDEADu);
    // before_start_932: lpCurrentChar < lpStart returns lpCurrentChar
    EXPECT_EQ(static_cast<i64>(call("CharPrevExA", 932, s + 3, s + 1, 0)) - static_cast<i64>(s), 1);
    // null_start off=1; null_current null
    (void)memory_.write_bytes(s, sj.data(), sj.size());
    EXPECT_EQ(call("CharPrevExA", 932, 0, s + 2, 0), s + 1);
    EXPECT_EQ(call("CharPrevExA", 932, s, 0, 0), 0u);
}

// -----------------------------------------------------------------------------
// mouse_event
// -----------------------------------------------------------------------------

TEST_F(WineStaplesUser32Test, MouseEventTakesTheSendInputPath) {
    // Learn mouse_event: one MOUSEINPUT through SendInput; no return value.
    EXPECT_EQ(find_export("mouse_event").stdcall_bytes, 20u);
    const HWND h = make_window(WS::VISIBLE | WS::POPUP, {0, 0, 2000, 2000}, {0, 0, 2000, 2000}, HWND_DESKTOP,
                               {0, 0});
    hwnd_mgr_.set_capture(h);
    seed();
    (void)call("mouse_event", 0x0002 /* LEFTDOWN */, 0, 0, 0, {0x5A5A});
    EXPECT_EQ(get_last_error(), 0xDEADu);
    windowing::MSG msg{};
    ASSERT_TRUE(queue_.peek(msg, 0, 0, 0, true));
    EXPECT_EQ(msg.message, windowing::WM::LBUTTONDOWN);
    EXPECT_EQ(msg.extra_info, 0x5A5Au);
}

}  // namespace
