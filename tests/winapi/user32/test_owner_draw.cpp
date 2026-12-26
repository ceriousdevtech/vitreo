/// @file test_owner_draw.cpp
/// @brief BS_OWNERDRAW / SS_OWNERDRAW controls ask their parent to paint them
///        with WM_DRAWITEM (MS Learn: DRAWITEMSTRUCT).

#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/user32/user32_ext.hpp>
#include <winapi/user32/user32_internal.hpp>
#include <winapi/user32/painting/painting.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/user32/classes/window_class.hpp>
#include <windowing/model/hwnd_manager.hpp>
#include <windowing/messages/message_queue.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <winapi/core/marshaler.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <capsule/vfs/vfs.hpp>
#include <winapi/user32/windows/draw_item_layout.hpp>
#include <array>
#include <cstdio>
#include <utility>
#include <vector>
#include <winapi/graphics/gdi32/gdi32.hpp>
#include <winapi/system/ntdll/object/handle.hpp>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;

constexpr u32 kWmPaint      = 0x000F;
constexpr u32 kWmDrawItem   = 0x002B;
constexpr u16 kAtomButton   = 0x0080;
constexpr u32 kBsOwnerDraw  = 0x0000000B;
constexpr u32 kBsPushButton = 0x00000000;
constexpr u32 kOdtButton    = 4;

class OwnerDrawTest : public ::testing::TestWithParam<bool> {
protected:
    static constexpr GuestAddr STACK_BASE = 0x80000;

    void SetUp() override {
        if (GetParam()) cpu_.init_long_mode();
        else cpu_.init_protected_mode();
        (void)memory_.map_region(0x1000, 0x10000, MemoryProtection::ReadWrite);
        (void)memory_.map_region(STACK_BASE, 0x10000, MemoryProtection::ReadWrite);

        mgr_ = std::make_unique<User32ExtManager>(
            memory_, vfs_, hwnd_mgr_, class_mgr_, bridge_, queue_);
        msgsend_ = std::make_unique<MessageSendManager>(hwnd_mgr_, queue_, bridge_);
        paint_ = std::make_unique<PaintingManager>();

        mgr_->set_message_send_manager(msgsend_.get());
        mgr_->set_painting_manager(paint_.get());

        // Record what the parent's window procedure receives.
        msgsend_->set_wndproc_callback(
            [this](HWND hwnd, u32 msg, u64 wParam, u64 lParam, u64) -> u64 {
                seen_hwnd_ = hwnd;
                seen_msg_ = msg;
                seen_wparam_ = wParam;
                seen_lparam_ = lParam;
                (void)memory_.read_bytes(lParam, seen_drawitem_.data(), seen_drawitem_.size());
                ++seen_count_;
                return 0;
            });

        WindowData parent{};
        parent.parent = HWND_DESKTOP;
        // SendMessage only dispatches to the guest wndproc callback when the
        // window actually has one; wndproc==0 means a host-backed window.
        parent.wndproc = 0x00401000;
        parent.client_rect = {0, 0, 400, 300};
        parent.visible = true;
        parent_ = hwnd_mgr_.create(parent);

        cpu_.gpr.rsp = STACK_BASE + 0x800;
    }

    HWND make_control(u32 button_style) {
        WindowData child{};
        child.parent = parent_;
        child.class_atom = kAtomButton;
        child.class_name = L"Button";
        child.style = button_style;
        child.ctrl_id = 2003;
        child.client_rect = {0, 0, 212, 99};
        child.visible = true;
        child.enabled = true;
        return hwnd_mgr_.create(child);
    }

    /// Drive CallWindowProcA(kNativeControlWndProc, hwnd, WM_PAINT, 0, 0),
    /// which is the path a subclassing app takes to reach the class proc.
    void call_native_wndproc(HWND hwnd, u32 msg, u64 wparam = 0) {
        DllExports exports = create_user32_ext_thunks(*mgr_);
        ExportEntry entry{};
        for (const auto& e : exports.entries) {
            if (e.name == "CallWindowProcA") { entry = e; break; }
        }
        ASSERT_TRUE(static_cast<bool>(entry.handler));

        Marshaler m(memory_);
        m.attach_cpu(cpu_);
        if (GetParam()) {
            cpu_.gpr.rcx = kNativeControlWndProc;
            cpu_.gpr.rdx = static_cast<u64>(hwnd);
            cpu_.gpr.r8  = msg;
            cpu_.gpr.r9  = wparam;
            (void)memory_.write_u64(cpu_.gpr.rsp + 0x28, 0); // lParam
        } else {
            const u32 args[] = {static_cast<u32>(kNativeControlWndProc), hwnd, msg, static_cast<u32>(wparam), 0};
            for (u32 i = 0; i < 5; ++i)
                (void)memory_.write_u32(cpu_.gpr.rsp + 4 + i * 4, args[i]);
        }
        entry.handler(m);
    }

    GuestMemory        memory_;
    capsule::Vfs       vfs_;
    HwndManager        hwnd_mgr_;
    WindowClassManager class_mgr_;
    CocoaBridge        bridge_;
    MessageQueue       queue_;
    std::unique_ptr<User32ExtManager>   mgr_;
    std::unique_ptr<MessageSendManager> msgsend_;
    std::unique_ptr<PaintingManager>    paint_;
    cpu::CpuState      cpu_;
    HWND               parent_ = 0;

    HWND seen_hwnd_ = 0;
    u32  seen_msg_ = 0;
    u64  seen_wparam_ = 0;
    u64  seen_lparam_ = 0;
    int  seen_count_ = 0;
    std::array<u8, 64> seen_drawitem_{};
};

TEST_P(OwnerDrawTest, OwnerDrawButtonSendsDrawItemToParent) {
    const HWND ctrl = make_control(kBsOwnerDraw);
    call_native_wndproc(ctrl, kWmPaint);

    ASSERT_EQ(seen_count_, 1) << "parent received no WM_DRAWITEM";
    EXPECT_EQ(seen_hwnd_, parent_);
    EXPECT_EQ(seen_msg_, kWmDrawItem);
    // wParam is the control id; lParam points at the DRAWITEMSTRUCT.
    EXPECT_EQ(seen_wparam_, 2003u);
    ASSERT_NE(seen_lparam_, 0u);

    // Offsets generated from the SDK declaration compiled on Windows, not Vitreo.
    const auto& layout = GetParam() ? vitreo::winapi::detail::draw_item_layout64
                                    : vitreo::winapi::detail::draw_item_layout32;
    const auto read = [&](u32 offset, u32 count = 4) {
        u64 value = 0;
        for (u32 i = 0; i < count; ++i) value |= static_cast<u64>(seen_drawitem_[offset + i]) << (i * 8);
        return value;
    };
    EXPECT_EQ(read(layout.CtlType), kOdtButton);
    EXPECT_EQ(read(layout.CtlID), 2003u);
    EXPECT_EQ(read(layout.itemID), 0u);
    EXPECT_EQ(read(layout.itemAction), 1u);
    EXPECT_EQ(read(layout.itemState), 0u);
    EXPECT_EQ(read(layout.hwndItem, GetParam() ? 8 : 4), ctrl);
    EXPECT_NE(read(layout.hDC, GetParam() ? 8 : 4), 0u);
    EXPECT_EQ(read(layout.rcItem_left), 0u);
    EXPECT_EQ(read(layout.rcItem_top), 0u);
    EXPECT_EQ(read(layout.rcItem_right), 212u);
    EXPECT_EQ(read(layout.rcItem_bottom), 99u);
    EXPECT_EQ(read(layout.itemData, GetParam() ? 8 : 4), 0u);
}

TEST_P(OwnerDrawTest, OrdinaryButtonDoesNotSendDrawItem) {
    const HWND ctrl = make_control(kBsPushButton);
    call_native_wndproc(ctrl, kWmPaint);
    EXPECT_EQ(seen_count_, 0) << "non-owner-draw button must not draw via parent";
}

TEST_P(OwnerDrawTest, NestedDrawItemKeepsOuterCallbackStorage) {
    const HWND outer = make_control(kBsOwnerDraw);
    const HWND inner = make_control(kBsOwnerDraw);
    bool inside = false;
    GuestAddr outer_address = 0;
    int deliveries = 0;
    msgsend_->set_wndproc_callback(
        [&](HWND, u32 msg, u64, u64 param, u64) -> u64 {
            EXPECT_EQ(msg, kWmDrawItem);
            ++deliveries;
            if (inside) {
                EXPECT_NE(param, outer_address);
                return 0;
            }
            outer_address = param;
            std::array<u8, 64> before{}, after{};
            EXPECT_TRUE(memory_.read_bytes(param, before.data(), before.size()).is_ok());
            inside = true;
            call_native_wndproc(inner, kWmPaint);
            EXPECT_TRUE(memory_.read_bytes(param, after.data(), after.size()).is_ok());
            EXPECT_EQ(before, after);
            return 0;
        });
    call_native_wndproc(outer, kWmPaint);
    EXPECT_EQ(deliveries, 2);
}

TEST_P(OwnerDrawTest, NativeControlClassCasingPreservesCallableBaseProcedure) {
    // Windows native_control_case_probe{32,64}.expected: every casing creates
    // the same class and Get/SetWindowLongPtr returns its callable base proc.
    for (const auto* name : {L"Button", L"button", L"BUTTON", L"Edit", L"EDIT",
                             L"RichEdit50W", L"RICHEDIT50W", L"richedit50w"}) {
        WindowData control{};
        control.class_name = name;
        EXPECT_TRUE(is_native_host_control(control));
        EXPECT_NE(effective_wndproc(control), 0u);
        control.wndproc = 0x401000;
        EXPECT_FALSE(is_native_host_control(control));
        EXPECT_EQ(effective_wndproc(control), 0x401000u);
    }
    for (const auto* name : {L"ButtonSuffix", L"Ed\u0131t", L"\u017Ftatic"}) {
        WindowData custom{};
        custom.class_name = name;
        EXPECT_FALSE(is_native_host_control(custom));
        EXPECT_EQ(effective_wndproc(custom), 0u);
    }
}

INSTANTIATE_TEST_SUITE_P(GuestBitness, OwnerDrawTest, ::testing::Bool());


// A check box / radio button is drawn by the Button class procedure with GDI
// (checkbox_layout_probe: 13x13 box at x 0, label from x 16, parent colours it
// with WM_CTLCOLORSTATIC), also when the button is subclassed or superclassed
// (VCL's TNewRadioButton, a theme engine) and its procedure forwards WM_PAINT
// with CallWindowProc: the native button behind it is transparent, so a
// class procedure that declined to paint left the radio invisible.
TEST_P(OwnerDrawTest, SubclassedRadioButtonIsPaintedByTheClassProcedure) {
    HandleTable handles;
    GdiManager gdi(handles);
    gdi.set_guest_memory(&memory_);
    gdi.set_hwnd_manager(&hwnd_mgr_);
    gdi.set_cocoa_bridge(&bridge_);
    mgr_->set_gdi_manager(&gdi);
    msgsend_->set_gdi_manager(&gdi);

    constexpr u32 kBsAutoRadioButton = 0x9, kWmCtlColorStatic = 0x138;
    WindowData child{};
    child.parent = parent_;
    child.class_atom = kAtomButton;
    child.class_name = L"TNewRadioButton";     // a VCL superclass of BUTTON
    child.native_control_class = L"Button";
    child.style = WS::CHILD | WS::VISIBLE | kBsAutoRadioButton;
    child.wndproc = 0x00402000;                // the subclass procedure
    child.title = L"I &accept the agreement";
    child.ctrl_id = 7;
    child.rect = {0, 0, 200, 17};
    child.client_rect = {0, 0, 200, 17};
    child.visible = true;
    child.enabled = true;
    const HWND radio = hwnd_mgr_.create(child);

    std::vector<std::pair<HWND, u32>> sent;
    HWND colored = 0;
    msgsend_->set_wndproc_callback([&](HWND hwnd, u32 msg, u64, u64 lParam, u64) -> u64 {
        sent.emplace_back(hwnd, msg);
        if (msg == kWmCtlColorStatic) colored = static_cast<HWND>(lParam);
        return 0;
    });
    // The subclass forwards WM_PAINT: CallWindowProc(the Button procedure),
    // here with a memory DC in wParam so the drawing can be read back.
    const Handle dc = gdi.create_compatible_dc(0);
    ASSERT_NE(dc, 0u);
    const Handle screen = gdi.get_dc(0);
    const Handle bmp = gdi.create_compatible_bitmap(screen, 200, 17);  // colour, not monochrome
    ASSERT_NE(bmp, 0u);
    const Handle old = gdi.select_object(dc, bmp);
    (void)gdi.fill_rect_gdi(dc, 0, 0, 200, 17, 0x00C800);  // a key colour
    call_native_wndproc(radio, kWmPaint, dc);

    EXPECT_EQ(colored, radio) << "the class procedure did not paint the subclassed radio";
    const u32 empty = gdi.get_pixel(dc, 195, 1) & 0xFFFFFF;
    bool box_drawn = false, label_drawn = false;
    for (i32 y = 2; y < 15; ++y) {
        for (i32 x = 0; x < 13; ++x) box_drawn |= (gdi.get_pixel(dc, x, y) & 0xFFFFFF) != empty;
        for (i32 x = 16; x < 60; ++x) label_drawn |= (gdi.get_pixel(dc, x, y) & 0xFFFFFF) != empty;
    }
    (void)gdi.select_object(dc, old);
    (void)gdi.delete_dc(dc);
    EXPECT_TRUE(box_drawn);
    EXPECT_TRUE(label_drawn);
    mgr_->set_gdi_manager(nullptr);
    msgsend_->set_gdi_manager(nullptr);
}

// DXSETUP's welcome page: the parent answers WM_CTLCOLORSTATIC with
// GetSysColorBrush(COLOR_WINDOW). radio_repaint_probe (interactive, x86 =
// x64): with a white brush the radio fills with it, the unchecked radio's box
// centre is white (an empty circle, not a black square) and a second paint
// changes no pixel.
TEST_P(OwnerDrawTest, RadioOnSystemColourBrushFillsAndRepaintsIdempotently) {
    HandleTable handles;
    GdiManager gdi(handles);
    gdi.set_guest_memory(&memory_);
    gdi.set_hwnd_manager(&hwnd_mgr_);
    gdi.set_cocoa_bridge(&bridge_);
    mgr_->set_gdi_manager(&gdi);
    msgsend_->set_gdi_manager(&gdi);

    constexpr u32 kBsAutoRadioButton = 0x9, kWmCtlColorStatic = 0x138;
    constexpr u64 kSysBrushWindow = 0x10000005;  // GetSysColorBrush(COLOR_WINDOW)
    WindowData child{};
    child.parent = parent_;
    child.class_atom = kAtomButton;
    child.class_name = L"Button";
    child.style = WS::CHILD | WS::VISIBLE | kBsAutoRadioButton;
    child.title = L"I &don't accept the agreement";
    child.ctrl_id = 5010;
    child.rect = {183, 280, 383, 296};
    child.client_rect = {0, 0, 200, 16};
    child.visible = true;
    child.enabled = true;
    const HWND radio = hwnd_mgr_.create(child);
    msgsend_->set_wndproc_callback([&](HWND, u32 msg, u64, u64, u64) -> u64 {
        return msg == kWmCtlColorStatic ? kSysBrushWindow : 0;
    });

    const Handle screen = gdi.get_dc(0);
    const Handle dc = gdi.create_compatible_dc(0);
    const Handle bmp = gdi.create_compatible_bitmap(screen, 200, 16);
    const Handle old = gdi.select_object(dc, bmp);
    (void)gdi.fill_rect_gdi(dc, 0, 0, 200, 16, 0x00C800);  // a key colour
    auto snapshot = [&] {
        std::vector<u32> px;
        for (i32 y = 0; y < 16; ++y)
            for (i32 x = 0; x < 200; ++x) px.push_back(gdi.get_pixel(dc, x, y) & 0xFFFFFF);
        return px;
    };
    call_native_wndproc(radio, kWmPaint, dc);
    const auto first = snapshot();
    call_native_wndproc(radio, kWmPaint, dc);
    const auto second = snapshot();
    EXPECT_EQ(first, second) << "a second paint changed pixels";
    EXPECT_EQ(first[0 * 200 + 199], 0xFFFFFFu) << "the COLOR_WINDOW brush did not fill the button";
    EXPECT_NE(first[8 * 200 + 6], 0x000000u) << "the unchecked radio's box is black";
    (void)gdi.select_object(dc, old);
    (void)gdi.delete_dc(dc);
    mgr_->set_gdi_manager(nullptr);
    msgsend_->set_gdi_manager(nullptr);
}
