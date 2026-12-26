/// @file test_user32_ext_monitors_display.cpp
/// @brief Monitors, virtual-screen metrics and display-mode switching: GetSystemMetrics,
///        MonitorFromPoint, GetMonitorInfo, exclusive display modes, DisplayConfig.

#include <set>
#include <tuple>
#include "user32_ext_thunk_harness.hpp"
#include "winapi/common/virtual_display_modes.hpp"

TEST_F(User32ExtThunkTest, VirtualScreenMetricsUseDocumentedIndexes) {
    // Microsoft Learn GetSystemMetrics: SM_XVIRTUALSCREEN=76 … SM_CY=79.
    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const auto get_system_metrics = find_export("GetSystemMetrics");
    ASSERT_TRUE(static_cast<bool>(get_system_metrics.handler));

    i32 host_w = 0;
    i32 host_h = 0;
    bridge_.get_screen_size(host_w, host_h);
    ASSERT_GT(host_w, 0);
    ASSERT_GT(host_h, 0);

    cpu_.gpr.rcx = 0; // SM_CXSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), host_w);

    cpu_.gpr.rcx = 78; // SM_CXVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax),
              bridge_.get_virtual_desktop_info().width);
    EXPECT_GT(static_cast<i32>(cpu_.gpr.rax), 0);

    cpu_.gpr.rcx = 79; // SM_CYVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax),
              bridge_.get_virtual_desktop_info().height);
    EXPECT_GT(static_cast<i32>(cpu_.gpr.rax), 0);

    cpu_.gpr.rcx = 45; // SM_CXEDGE
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 2);
    cpu_.gpr.rcx = 46; // SM_CYEDGE
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 2);
}

TEST_F(User32ExtThunkTest, VirtualFullscreenRemapsMonitorInfoAndVirtualMetrics) {
    // Exclusive/virtual mode must make GetMonitorInfo + SM_*VIRTUALSCREEN
    // agree with SM_CX/CYSCREEN, not keep host multi-monitor bounds.
    WindowData data{};
    data.parent = HWND_DESKTOP;
    data.rect = {0, 0, 1024, 768};
    data.client_rect = {0, 0, 1024, 768};
    const HWND hwnd = hwnd_mgr_.create(data);
    mgr_->apply_virtual_display_mode(hwnd, 1024, 768, 32);

    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const auto get_system_metrics = find_export("GetSystemMetrics");
    ASSERT_TRUE(static_cast<bool>(get_system_metrics.handler));

    cpu_.gpr.rcx = 0; // SM_CXSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 1024);
    cpu_.gpr.rcx = 1; // SM_CYSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 768);
    cpu_.gpr.rcx = 76; // SM_XVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 0);
    cpu_.gpr.rcx = 77; // SM_YVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 0);
    cpu_.gpr.rcx = 78; // SM_CXVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 1024);
    cpu_.gpr.rcx = 79; // SM_CYVIRTUALSCREEN
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 768);
    cpu_.gpr.rcx = 80; // SM_CMONITORS
    get_system_metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 1);

    const GuestAddr info = BUF_ADDR;
    (void)memory_.write_u32(info, 40); // sizeof(MONITORINFO)
    cpu_.gpr.rcx = 0x000D0001u;
    cpu_.gpr.rdx = info;
    mgr_->impl_GetMonitorInfoA(marshaler);
    ASSERT_EQ(cpu_.gpr.rax, 1u);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(info + 4).value_or(0)), 0);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(info + 8).value_or(0)), 0);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(info + 12).value_or(0)), 1024);
    EXPECT_EQ(static_cast<i32>(memory_.read_u32(info + 16).value_or(0)), 768);
    EXPECT_EQ(memory_.read_u32(info + 36).value_or(0), 1u); // MONITORINFOF_PRIMARY
}

// MonitorFromPoint(POINT pt, DWORD dwFlags): the 8-byte POINT is passed by
// value -- one packed register on Win64 (RCX, flags in RDX), two stack
// DWORDs on Win32 (12 bytes popped). Learn dwFlags: DEFAULTTONULL (0) ->
// NULL, DEFAULTTOPRIMARY (1) -> primary, DEFAULTTONEAREST (2) -> nearest,
// for a point on no monitor.
TEST_F(User32ExtThunkTest, MonitorFromPointDecodesPointByValueAndFlags) {
    const auto monitors = bridge_.get_all_monitor_info();
    ASSERT_FALSE(monitors.empty());
    u32 primary = 0;
    i32 max_right = monitors[0].right;
    for (usize i = 0; i < monitors.size(); ++i) {
        if (monitors[i].primary && primary == 0) {
            primary = 0x000D0001u + static_cast<u32>(i);
        }
        max_right = std::max(max_right, monitors[i].right);
    }
    ASSERT_NE(primary, 0u);
    const auto& first = monitors[primary - 0x000D0001u];
    const i32 in_x = first.left + 3;
    const i32 in_y = first.top + (first.bottom - first.top) / 2;
    i32 max_bottom = first.bottom;
    for (const auto& mi : monitors) max_bottom = std::max(max_bottom, mi.bottom);
    const i32 off_x = max_right + 100000;
    const i32 off_y = max_bottom + 100000;

    const auto monitor_from_point = find_export("MonitorFromPoint");
    ASSERT_TRUE(static_cast<bool>(monitor_from_point.handler));
    EXPECT_EQ(monitor_from_point.stdcall_bytes, 12u);

    cpu_.mode = cpu::CpuMode::Long;
    Marshaler m64(memory_);
    m64.attach_cpu(cpu_);
    const auto call64 = [&](i32 x, i32 y, u32 flags) {
        cpu_.gpr.rcx = static_cast<u64>(static_cast<u32>(x)) |
                       (static_cast<u64>(static_cast<u32>(y)) << 32);
        cpu_.gpr.rdx = flags;
        cpu_.gpr.r8 = 0xFFFFFFFFull; // stale register: must not be the flags
        monitor_from_point.handler(m64);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    EXPECT_EQ(call64(in_x, in_y, 0), primary);
    EXPECT_EQ(call64(off_x, off_y, 0), 0u);
    EXPECT_EQ(call64(off_x, off_y, 1), primary);
    // Far right of every monitor: the nearest is one whose right edge is the
    // maximum (distance is measured to the rectangle, not to its centre).
    const u32 nearest = call64(off_x, in_y, 2);
    ASSERT_NE(nearest, 0u);
    EXPECT_EQ(monitors[nearest - 0x000D0001u].right, max_right);
    // A point on no monitor with an undocumented flag value gets NULL.
    EXPECT_EQ(call64(off_x, off_y, 7), 0u);

    cpu_.mode = cpu::CpuMode::Protected;
    Marshaler m32(memory_);
    m32.attach_cpu(cpu_);
    const auto call32 = [&](i32 x, i32 y, u32 flags) {
        (void)memory_.write_u32(cpu_.gpr.rsp + 4, static_cast<u32>(x));
        (void)memory_.write_u32(cpu_.gpr.rsp + 8, static_cast<u32>(y));
        (void)memory_.write_u32(cpu_.gpr.rsp + 12, flags);
        monitor_from_point.handler(m32);
        return static_cast<u32>(cpu_.gpr.rax);
    };
    EXPECT_EQ(call32(in_x, in_y, 0), primary);
    EXPECT_EQ(call32(off_x, off_y, 0), 0u);
    EXPECT_EQ(call32(off_x, off_y, 1), primary);
}

TEST_F(User32ExtThunkTest, DisplayModeSendsTopLevelAndPostsChildBeforePaint) {
    WindowData data{};
    data.parent = HWND_DESKTOP;
    data.style = WS::VISIBLE;
    data.visible = true;
    data.wndproc = 0x401000;
    const HWND hwnd = hwnd_mgr_.create(data);

    WindowData peer_data = data;
    peer_data.wndproc = 0x402000;
    const HWND peer = hwnd_mgr_.create(peer_data);

    WindowData child_data = data;
    child_data.parent = hwnd;
    child_data.wndproc = 0x403000;
    const HWND child = hwnd_mgr_.create(child_data);

    PaintingManager painting(&hwnd_mgr_);
    mgr_->set_painting_manager(&painting);

    MessageSendManager message_send(hwnd_mgr_, queue_, bridge_);
    std::vector<HWND> sent_to;
    std::vector<u32> placement;
    message_send.set_wndproc_callback(
        [&](HWND target, u32 message, u64 wparam, u64 lparam, u64) {
            if (message != 0x007Eu) {
                // The target window is then placed over the mode with the
                // SetWindowPos sequence.
                EXPECT_EQ(target, hwnd);
                placement.push_back(message);
                return 0u;
            }
            EXPECT_EQ(wparam, 8u);
            EXPECT_EQ(lparam, 0x01E00280u);
            sent_to.push_back(target);
            return 0u;
        });
    mgr_->set_message_send_manager(&message_send);
    mgr_->apply_virtual_display_mode(hwnd, 640, 480, 8);

    ASSERT_EQ(sent_to.size(), 2u);
    // WM_DISPLAYCHANGE requires sent top-level and posted child delivery;
    // it does not prescribe relative order among the top-level recipients.
    const std::vector<HWND> expected_tops{hwnd, peer};
    EXPECT_TRUE(std::is_permutation(sent_to.begin(), sent_to.end(),
                                    expected_tops.begin(), expected_tops.end()));

    // WM_SIZE comes from DefWindowProc(WM_WINDOWPOSCHANGED), which this
    // test procedure does not call; nothing is posted in its place.
    EXPECT_EQ(placement, (std::vector<u32>{WM::WINDOWPOSCHANGING, 0x0083u /* WM_NCCALCSIZE */,
                                           0x0085u /* WM_NCPAINT */,
                                           WM::WINDOWPOSCHANGED}));
    MSG msg{};
    ASSERT_TRUE(queue_.get(msg));
    EXPECT_EQ(msg.hwnd, child);
    EXPECT_EQ(msg.message, 0x007Eu); // child delivery is posted
    EXPECT_TRUE(queue_.empty());
    EXPECT_TRUE(painting.needs_paint(hwnd));
}

TEST_F(User32ExtThunkTest, VirtualFullscreenPlacementKeepsWindowAndDisplayIndependent) {
    // Learn SetWindowPos: cx/cy and X/Y apply unless NOSIZE/NOMOVE.
    // Windows x86/x64: dxgi_exclusive_fullscreen_probe window-resize,
    // "guest approved larger window": HWND grows/moves while the display
    // and swap-chain buffers remain in the lower mode.
    for (const bool wide : {false, true}) {
        SCOPED_TRACE(wide ? "x64" : "x86");
        mgr_->set_is_64bit(wide);
        cpu_.mode = wide ? cpu::CpuMode::Long : cpu::CpuMode::Protected;
        WindowData data{};
        data.parent = HWND_DESKTOP;
        data.style = WS::POPUP | WS::VISIBLE;
        data.rect = {0, 0, 640, 480};
        data.client_rect = data.rect;
        const HWND hwnd = hwnd_mgr_.create(data);
        mgr_->apply_virtual_display_mode(hwnd, 640, 480, 32);
        auto invoke = [&](const char* name, std::initializer_list<u32> args) {
            if (wide) {
                const std::vector<u32> values(args);
                cpu_.gpr.rcx = values[0];
                cpu_.gpr.rdx = values[1];
                cpu_.gpr.r8 = values[2];
                cpu_.gpr.r9 = values[3];
                for (usize i = 4; i < values.size(); ++i)
                    (void)memory_.write_u64(cpu_.gpr.rsp + 0x28 + (i - 4) * 8, values[i]);
            } else {
                usize i = 1;
                for (const auto value : args)
                    (void)memory_.write_u32(cpu_.gpr.rsp + 4 * i++, value);
            }
            Marshaler marshaler(memory_);
            marshaler.attach_cpu(cpu_);
            find_export(name).handler(marshaler);
            EXPECT_EQ(cpu_.gpr.rax, 1u);
        };
        auto expect_rect = [&](i32 x, i32 y, i32 w, i32 h) {
            const WindowData* win = hwnd_mgr_.find(hwnd);
            ASSERT_NE(win, nullptr);
            EXPECT_EQ(win->rect.left, x);
            EXPECT_EQ(win->rect.top, y);
            EXPECT_EQ(win->rect.width(), w);
            EXPECT_EQ(win->rect.height(), h);
            EXPECT_EQ(win->client_rect.width(), w);
            EXPECT_EQ(win->client_rect.height(), h);
            ASSERT_TRUE(mgr_->virtual_display_size().has_value());
            EXPECT_EQ(*mgr_->virtual_display_size(), (std::pair<u32, u32>{640, 480}));
        };
        invoke("SetWindowPos", {hwnd, 0, 13, 17, 1280, 720, 0x0014});
        expect_rect(13, 17, 1280, 720);
        invoke("SetWindowPos", {hwnd, 0, 23, 29, 1, 1, 0x0015}); // NOSIZE
        expect_rect(23, 29, 1280, 720);
        invoke("SetWindowPos", {hwnd, 0, 1, 1, 800, 600, 0x0016}); // NOMOVE
        expect_rect(23, 29, 800, 600);
        invoke("MoveWindow", {hwnd, 31, 37, 1024, 768, 1});
        expect_rect(31, 37, 1024, 768);
        // A physical Cocoa fullscreen resize is presentation geometry, not
        // another guest SetWindowPos or display-mode request.
        EXPECT_TRUE(bridge_.on_native_resize(hwnd, 1920, 1080));
        mgr_->drain_pending_native_resizes(hwnd_mgr_.find(hwnd)->owner_thread_id);
        expect_rect(31, 37, 1024, 768);
        mgr_->apply_virtual_display_mode(NULL_HWND, 0, 0, 0);
    }
}

// VK_EXT_full_screen_exclusive names its display by HMONITOR: the display's own
// size and modes, whatever mode is set, and the mode ChangeDisplaySettings set.
TEST_F(User32ExtThunkTest, ExclusiveTargetDescribesTheNamedMonitor) {
    const auto monitors = find_export("MonitorFromPoint");
    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    cpu_.gpr.rcx = 0;
    cpu_.gpr.rdx = 1;  // MONITOR_DEFAULTTOPRIMARY
    monitors.handler(marshaler);
    const u64 primary = cpu_.gpr.rax;
    ASSERT_NE(primary, 0u);
    EXPECT_FALSE(mgr_->exclusive_target(0).has_value());
    EXPECT_FALSE(mgr_->exclusive_target(0x1234567).has_value());
    const auto before = mgr_->exclusive_target(primary);
    ASSERT_TRUE(before.has_value());
    const std::pair<u32, u32> own{static_cast<u32>(before->output.width()), static_cast<u32>(before->output.height())};
    EXPECT_NE(std::ranges::find(before->modes, own), before->modes.end());
    mgr_->apply_virtual_display_mode(NULL_HWND, 1280, 720, 32);
    const auto during = mgr_->exclusive_target(primary);
    ASSERT_TRUE(during.has_value());
    EXPECT_EQ(during->output.width(), before->output.width());
    EXPECT_EQ(during->output.height(), before->output.height());
    EXPECT_EQ(during->modes, before->modes);
    mgr_->apply_virtual_display_mode(NULL_HWND, 0, 0, 0);
    EXPECT_FALSE(mgr_->exclusive_target(primary)->set_mode.has_value());
}

// DXGI exclusive full-screen with DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH uses
// the virtual display mode DirectDraw/D3D9 use: the mode reaches
// GetSystemMetrics, WM_DISPLAYCHANGE is sent to top-levels (Learn
// WM_DISPLAYCHANGE: wParam bits per pixel, lParam LOWORD width / HIWORD
// height), the window takes the mode and gets WM_SIZE. Leaving restores the
// desktop mode -- a resolution change, so WM_DISPLAYCHANGE again -- and the
// window rectangle through SetWindowPos.
TEST_F(User32ExtThunkTest, ExclusiveDisplayModeSwitchIsPublishedAndRestored) {
    WindowData data{};
    data.parent = HWND_DESKTOP;
    data.wndproc = 0x401000;
    data.style = WS::POPUP | WS::VISIBLE;
    data.visible = true;
    data.rect = {100, 100, 740, 580};
    data.client_rect = {0, 0, 640, 480};
    const HWND hwnd = hwnd_mgr_.create(data);

    MessageSendManager message_send(hwnd_mgr_, queue_, bridge_);
    std::vector<std::tuple<HWND, u32, u64, u64>> sent;
    message_send.set_wndproc_callback(
        [&](HWND target, u32 message, u64 wparam, u64 lparam, u64) {
            sent.emplace_back(target, message, wparam, lparam);
            return 0u;
        });
    mgr_->set_message_send_manager(&message_send);

    const MonitorInfo primary = bridge_.get_primary_monitor_info();
    const i32 desk_w = primary.right - primary.left;
    const i32 desk_h = primary.bottom - primary.top;
    ASSERT_GT(desk_w, 0);
    ASSERT_TRUE(mgr_->enter_exclusive_display(hwnd, {0, 0, desk_w, desk_h},
                                              1280, 720, true));
    ASSERT_TRUE(mgr_->virtual_display_size().has_value());
    EXPECT_EQ(*mgr_->virtual_display_size(), (std::pair<u32, u32>{1280, 720}));
    ASSERT_GE(sent.size(), 3u);
    EXPECT_EQ(sent.front(), (std::tuple<HWND, u32, u64, u64>{
                                hwnd, 0x007Eu, 32u, (720u << 16) | 1280u}));
    // Then the SetWindowPos sequence over the mode; its WM_SIZE comes from
    // DefWindowProc, which this procedure does not call, so none is posted.
    EXPECT_EQ(std::get<1>(sent[1]), WM::WINDOWPOSCHANGING);
    EXPECT_EQ(std::get<1>(sent.back()), WM::WINDOWPOSCHANGED);
    const WindowData* win = hwnd_mgr_.find(hwnd);
    ASSERT_NE(win, nullptr);
    EXPECT_EQ(win->rect.left, 0);
    EXPECT_EQ(win->rect.top, 0);
    EXPECT_EQ(win->rect.width(), 1280);
    EXPECT_EQ(win->client_rect.height(), 720);
    MSG msg{};

    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const auto metrics = find_export("GetSystemMetrics");
    cpu_.gpr.rcx = 0;  // SM_CXSCREEN
    metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), 1280);

    sent.clear();
    while (queue_.get(msg)) {}
    mgr_->leave_exclusive_display(hwnd, true,
                                  windowing::Rect{100, 100, 740, 580});
    EXPECT_FALSE(mgr_->virtual_display_size().has_value());
    ASSERT_FALSE(sent.empty());
    EXPECT_EQ(sent.front(),
              (std::tuple<HWND, u32, u64, u64>{
                  hwnd, 0x007Eu, 32u,
                  (static_cast<u64>(desk_h) << 16) | static_cast<u64>(desk_w)}));
    EXPECT_EQ(win->rect.left, 100);
    EXPECT_EQ(win->rect.top, 100);
    EXPECT_EQ(win->rect.width(), 640);
    EXPECT_EQ(win->rect.height(), 480);
    cpu_.gpr.rcx = 0;
    metrics.handler(marshaler);
    EXPECT_EQ(static_cast<i32>(cpu_.gpr.rax), desk_w);
    mgr_->set_message_send_manager(nullptr);
}

// Learn ChangeDisplaySettingsEx "changes the settings of the specified display
// device": it names no window. A mode set before the application's full-screen
// window exists is kept, a window that covers it presents it, a smaller one
// does not, and destroying the presenting window leaves the mode in place.
TEST_F(User32ExtThunkTest, DisplayModeOutlivesItsWindowAndIsTakenByTheOneCoveringIt) {
    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const auto change = [&](u32 width, u32 height) {
        const GuestAddr mode = BUF_ADDR;
        const std::vector<u8> zero(220, 0);
        (void)memory_.write_bytes(mode, zero.data(), zero.size());
        (void)memory_.write_u16(mode + 36, 124);          // DEVMODEA.dmSize
        (void)memory_.write_u32(mode + 40, 0x00180000u);  // DM_PELSWIDTH | HEIGHT
        (void)memory_.write_u32(mode + 108, width);
        (void)memory_.write_u32(mode + 112, height);
        cpu_.gpr.rcx = width != 0 ? mode : 0;
        cpu_.gpr.rdx = 4;  // CDS_FULLSCREEN
        mgr_->impl_ChangeDisplaySettingsA(marshaler);
        return static_cast<i32>(cpu_.gpr.rax);
    };
    const auto create = [&](windowing::Rect rect) {
        WindowData data{};
        data.parent = HWND_DESKTOP;
        data.style = WS::POPUP;
        data.rect = rect;
        data.client_rect = {0, 0, rect.width(), rect.height()};
        return hwnd_mgr_.create(data);
    };
    constexpr u32 kShow = 0x0001 | 0x0002 | 0x0004 | 0x0010 | 0x0040;

    ASSERT_EQ(change(1280, 720), 0) << "no window is visible yet";
    ASSERT_TRUE(mgr_->virtual_display_size().has_value());
    EXPECT_EQ(*mgr_->virtual_display_size(), (std::pair<u32, u32>{1280, 720}));

    const HWND small = create({0, 0, 640, 480});
    ASSERT_TRUE(mgr_->apply_set_window_pos(small, NULL_HWND, 0, 0, 0, 0, kShow, false));
    EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(small));

    const HWND first = create({0, 0, 1280, 720});
    EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(first)) << "still hidden";
    ASSERT_TRUE(mgr_->apply_set_window_pos(first, NULL_HWND, 0, 0, 0, 0, kShow, false));
    EXPECT_TRUE(mgr_->is_virtual_fullscreen_window(first));

    mgr_->window_destroyed(first);
    hwnd_mgr_.destroy(first);
    EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(first));
    EXPECT_TRUE(mgr_->virtual_display_size().has_value()) << "the display keeps its mode";

    const HWND second = create({100, 100, 740, 580});
    ASSERT_TRUE(mgr_->apply_set_window_pos(second, NULL_HWND, 0, 0, 0, 0, kShow, false));
    EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(second));
    ASSERT_TRUE(mgr_->apply_set_window_pos(second, NULL_HWND, 0, 0, 1280, 720, 0x0014, false));
    EXPECT_TRUE(mgr_->is_virtual_fullscreen_window(second));

    ASSERT_EQ(change(0, 0), 0);
    EXPECT_FALSE(mgr_->virtual_display_size().has_value());
    EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(second));

    // A mode another API set for its own window is not handed on.
    mgr_->apply_virtual_display_mode(small, 1280, 720, 32);
    ASSERT_TRUE(mgr_->apply_set_window_pos(second, NULL_HWND, 0, 0, 1280, 720, 0x0034, false));
    EXPECT_TRUE(mgr_->is_virtual_fullscreen_window(small));
    mgr_->apply_virtual_display_mode(NULL_HWND, 0, 0, 0);
}

// Learn: ChangeDisplaySettingsEx tells every running application
// (WM_DISPLAYCHANGE) and names no window. The caller's own window has handled
// the message on return; one of another thread gets it when that thread next
// looks at its messages, and the caller does not wait for it: a render thread
// that sets the mode while its window thread waits for it would
// never return. Neither window is moved or sized, and restoring the desktop mode is
// a change as well.
TEST_F(User32ExtThunkTest, DisplayModeChangeDoesNotWaitForAnotherThreadsWindow) {
    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    constexpr u32 kOtherThread = 0x7001;
    const u32 caller = ThreadManager::get_current_thread_id_static();
    ASSERT_NE(caller, kOtherThread);
    const auto create = [&](u32 owner) {
        WindowData data{};
        data.parent = HWND_DESKTOP;
        data.wndproc = 0x401000;
        data.style = WS::POPUP | WS::VISIBLE;
        data.visible = true;
        data.rect = {320, 180, 1600, 900};
        data.client_rect = {0, 0, 1280, 720};
        const HWND hwnd = hwnd_mgr_.create(data);
        hwnd_mgr_.find(hwnd)->owner_thread_id = owner;
        return hwnd;
    };
    const HWND own = create(caller);
    const HWND other = create(kOtherThread);

    MessageSendManager message_send(hwnd_mgr_, queue_, bridge_);
    std::vector<std::tuple<HWND, u32, u64>> sent;
    message_send.set_wndproc_callback([&](HWND target, u32 message, u64, u64 lparam, u64) {
        sent.emplace_back(target, message, lparam);
        return 0u;
    });
    mgr_->set_message_send_manager(&message_send);

    const std::vector<u8> zero(220, 0);
    (void)memory_.write_bytes(BUF_ADDR, zero.data(), zero.size());
    (void)memory_.write_u16(BUF_ADDR + 36, 124);          // DEVMODEA.dmSize
    (void)memory_.write_u32(BUF_ADDR + 40, 0x00180000u);  // DM_PELSWIDTH | HEIGHT
    (void)memory_.write_u32(BUF_ADDR + 108, 1280);
    (void)memory_.write_u32(BUF_ADDR + 112, 720);
    cpu_.gpr.rcx = BUF_ADDR;
    cpu_.gpr.rdx = 4;  // CDS_FULLSCREEN
    mgr_->impl_ChangeDisplaySettingsA(marshaler);
    ASSERT_EQ(static_cast<i32>(cpu_.gpr.rax), 0);

    using Sent = std::vector<std::tuple<HWND, u32, u64>>;
    constexpr u64 kMode = (720u << 16) | 1280u;
    EXPECT_EQ(sent, (Sent{{own, 0x007Eu, kMode}})) << "no placement either";
    sent.clear();
    // The owner takes it from its sent messages.
    ThreadManager::set_current_thread_id(kOtherThread);
    EXPECT_TRUE(queue_.dispatch_sent_messages(kOtherThread));
    ThreadManager::set_current_thread_id(caller);
    EXPECT_EQ(sent, (Sent{{other, 0x007Eu, kMode}}));
    for (const HWND hwnd : {own, other}) {
        EXPECT_FALSE(mgr_->is_virtual_fullscreen_window(hwnd)) << "covers no mode";
        EXPECT_EQ(hwnd_mgr_.find(hwnd)->rect.left, 320);
        EXPECT_EQ(hwnd_mgr_.find(hwnd)->rect.width(), 1280);
    }

    sent.clear();
    cpu_.gpr.rcx = 0;
    cpu_.gpr.rdx = 0;
    mgr_->impl_ChangeDisplaySettingsA(marshaler);
    const MonitorInfo primary = bridge_.get_primary_monitor_info();
    EXPECT_EQ(sent, (Sent{{own, 0x007Eu,
                           (static_cast<u64>(primary.bottom - primary.top) << 16) |
                               static_cast<u64>(primary.right - primary.left)}}));
    mgr_->set_message_send_manager(nullptr);
}

// The size GetMonitorInfo reports is one of the listed modes, so a borderless
// window sized to a listed mode can cover the screen. On a scaled display it
// is not the first mode, which is the panel's own pixels.
TEST_F(User32ExtThunkTest, DisplayModesIncludeTheDesktopsOwnSize) {
    using vitreo::winapi::virtual_display_modes;
    const auto count = [](const auto& modes, u32 width, u32 height) {
        return std::count_if(modes.begin(), modes.end(), [&](const auto& mode) {
            return mode.width == width && mode.height == height;
        });
    };
    const auto scaled = virtual_display_modes(3600, 2338, 1800, 1169);
    EXPECT_EQ(scaled.front().width, 3600u);
    EXPECT_EQ(count(scaled, 1800, 1169), 1);
    EXPECT_EQ(count(scaled, 1920, 1080), 1);
    EXPECT_EQ(count(virtual_display_modes(3840, 2160, 1920, 1080), 1920, 1080), 1);
    EXPECT_EQ(count(virtual_display_modes(1920, 1080, 1920, 1080), 1920, 1080), 1);

    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const MonitorInfo primary = bridge_.get_primary_monitor_info();
    bool found = false;
    for (u32 index = 0; index < 64 && !found; ++index) {
        cpu_.gpr.rcx = 0;
        cpu_.gpr.rdx = index;
        cpu_.gpr.r8 = BUF_ADDR;
        mgr_->impl_EnumDisplaySettingsW(marshaler);
        if (cpu_.gpr.rax == 0) break;
        found = static_cast<i32>(memory_.read_u32(BUF_ADDR + 172).value()) ==
                    primary.right - primary.left &&
                static_cast<i32>(memory_.read_u32(BUF_ADDR + 176).value()) ==
                    primary.bottom - primary.top;
    }
    EXPECT_TRUE(found);
}

// Learn, EnumDisplaySettings / ChangeDisplaySettings: a program sets a mode it
// found in the list. Every rate that can be set is listed, 60 Hz among them,
// and one that is not listed is DISP_CHANGE_BADMODE.
TEST_F(User32ExtThunkTest, EveryModeIsListedAtTheRatesThatCanBeSet) {
    using vitreo::winapi::virtual_display_rates;
    using vitreo::winapi::closest_virtual_display_rate;
    EXPECT_EQ(virtual_display_rates(240.0), (std::vector<double>{60.0, 240.0}));
    EXPECT_EQ(virtual_display_rates(60.0), (std::vector<double>{60.0}));
    EXPECT_EQ(virtual_display_rates(59.94), (std::vector<double>{59.94}));
    EXPECT_EQ(virtual_display_rates(50.0), (std::vector<double>{50.0, 60.0}));
    EXPECT_EQ(virtual_display_rates(0.0), (std::vector<double>{60.0}));
    EXPECT_EQ(closest_virtual_display_rate(240.0, 0, 0), 240.0);
    EXPECT_EQ(closest_virtual_display_rate(240.0, 60, 1), 60.0);
    EXPECT_EQ(closest_virtual_display_rate(240.0, 60000, 1001), 60.0);
    EXPECT_EQ(closest_virtual_display_rate(240.0, 200, 1), 240.0);

    cpu_.mode = cpu::CpuMode::Long;
    Marshaler marshaler(memory_);
    marshaler.attach_cpu(cpu_);
    const auto enumerate = [&](u32 index) {
        const std::vector<u8> zero(156, 0);
        (void)memory_.write_bytes(BUF_ADDR, zero.data(), zero.size());
        (void)memory_.write_u16(BUF_ADDR + 36, 156);  // DEVMODEA.dmSize
        cpu_.gpr.rcx = 0;
        cpu_.gpr.rdx = index;
        cpu_.gpr.r8 = BUF_ADDR;
        mgr_->impl_EnumDisplaySettingsA(marshaler);
        return cpu_.gpr.rax != 0;
    };
    const auto field = [&](u32 offset) { return memory_.read_u32(BUF_ADDR + offset).value(); };
    const auto change = [&](u32 flags) {
        cpu_.gpr.rcx = BUF_ADDR;
        cpu_.gpr.rdx = flags;
        mgr_->impl_ChangeDisplaySettingsA(marshaler);
        return static_cast<i32>(cpu_.gpr.rax);
    };
    constexpr u32 kCurrent = 0xFFFFFFFFu, kTest = 2, kFullScreen = 4;
    constexpr u32 kWidth = 108, kHeight = 112, kRate = 120;
    ASSERT_TRUE(enumerate(kCurrent));
    const u32 native = field(kRate);

    std::set<std::tuple<u32, u32, u32>> listed;
    u32 count = 0;
    for (; count < 256 && enumerate(count); ++count) {
        listed.emplace(field(kWidth), field(kHeight), field(kRate));
        EXPECT_EQ(change(kTest), 0) << "a listed mode is accepted";
    }
    EXPECT_EQ(listed.size(), count) << "no mode twice";
    ASSERT_GT(count, 0u);
    for (const auto& [width, height, rate] : listed) {
        EXPECT_TRUE(listed.contains({width, height, 60u}) || native == 59u /* 59.94 Hz: its own rate stands for 60 */) << width << 'x' << height;
        EXPECT_TRUE(listed.contains({width, height, native})) << width << 'x' << height;
    }
    ASSERT_TRUE(enumerate(0));
    (void)memory_.write_u32(BUF_ADDR + kRate, 61);
    EXPECT_EQ(change(kTest), -2) << "DISP_CHANGE_BADMODE: not in the list";

    // The current mode is the one that was set, until it is restored.
    ASSERT_TRUE(enumerate(0));
    (void)memory_.write_u32(BUF_ADDR + kWidth, 640);
    (void)memory_.write_u32(BUF_ADDR + kHeight, 480);
    const u32 other = std::get<2>(*listed.begin());
    (void)memory_.write_u32(BUF_ADDR + kRate, other);
    ASSERT_EQ(change(kFullScreen), 0);
    ASSERT_TRUE(enumerate(kCurrent));
    EXPECT_EQ(field(kWidth), 640u);
    EXPECT_EQ(field(kRate), other);
    cpu_.gpr.rcx = 0;
    cpu_.gpr.rdx = 0;
    mgr_->impl_ChangeDisplaySettingsA(marshaler);
    ASSERT_TRUE(enumerate(kCurrent));
    EXPECT_EQ(field(kRate), native);
}

// Without DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH "DXGI defaults to the desktop
// resolution" (Learn, DXGI best practices): the window covers the output
// and gets WM_SIZE; the resolution does not change, so no WM_DISPLAYCHANGE.
TEST_F(User32ExtThunkTest, ExclusiveDisplayWithoutModeSwitchOnlyCoversOutput) {
    WindowData data{};
    data.parent = HWND_DESKTOP;
    data.wndproc = 0x401000;
    data.style = WS::POPUP | WS::VISIBLE;
    data.visible = true;
    data.rect = {100, 100, 740, 580};
    data.client_rect = {0, 0, 640, 480};
    const HWND hwnd = hwnd_mgr_.create(data);
    MessageSendManager message_send(hwnd_mgr_, queue_, bridge_);
    std::vector<u32> sent;
    message_send.set_wndproc_callback(
        [&](HWND, u32 message, u64, u64, u64) {
            sent.push_back(message);
            return 0u;
        });
    mgr_->set_message_send_manager(&message_send);

    ASSERT_TRUE(mgr_->enter_exclusive_display(hwnd, {0, 0, 1600, 900}, 1600,
                                              900, false));
    EXPECT_FALSE(mgr_->virtual_display_size().has_value());
    EXPECT_EQ(std::count(sent.begin(), sent.end(), 0x007Eu), 0);
    const WindowData* win = hwnd_mgr_.find(hwnd);
    ASSERT_NE(win, nullptr);
    EXPECT_EQ(win->rect.width(), 1600);
    EXPECT_EQ(win->client_rect.height(), 900);
    // Placed with the SetWindowPos sequence (WM_SIZE via DefWindowProc).
    EXPECT_NE(std::find(sent.begin(), sent.end(), WM::WINDOWPOSCHANGED), sent.end());

    sent.clear();
    mgr_->leave_exclusive_display(hwnd, false,
                                  windowing::Rect{100, 100, 740, 580});
    EXPECT_EQ(std::count(sent.begin(), sent.end(), 0x007Eu), 0);
    EXPECT_EQ(win->rect.left, 100);
    EXPECT_EQ(win->rect.width(), 640);
    EXPECT_FALSE(mgr_->enter_exclusive_display(0xBAD0, {0, 0, 10, 10}, 10, 10,
                                               false))
        << "not a window";
    mgr_->set_message_send_manager(nullptr);
}

TEST_F(User32ExtThunkTest, DisplayConfigBufferSizesMatchActiveMonitors) {
    // Learn: GetDisplayConfigBufferSizes / QueryDisplayConfig must succeed on a
    // WDDM-like desktop and agree with EnumDisplayMonitors occupancy.
    Marshaler m(memory_);
    m.attach_cpu(cpu_);

    const GuestAddr path_count_addr = BUF_ADDR;
    const GuestAddr mode_count_addr = BUF_ADDR + 4;
    const GuestAddr path_array = BUF_ADDR + 0x100;
    const GuestAddr mode_array = BUF_ADDR + 0x1000;

    cpu_.gpr.rcx = 0x2; // QDC_ONLY_ACTIVE_PATHS
    cpu_.gpr.rdx = path_count_addr;
    cpu_.gpr.r8 = mode_count_addr;
    mgr_->impl_GetDisplayConfigBufferSizes(m);
    EXPECT_EQ(cpu_.gpr.rax, 0u); // ERROR_SUCCESS

    const u32 path_count = memory_.read_u32(path_count_addr).value_or(0);
    const u32 mode_count = memory_.read_u32(mode_count_addr).value_or(0);
    ASSERT_GE(path_count, 1u);
    EXPECT_EQ(mode_count, path_count * 2u);

    (void)memory_.write_u32(path_count_addr, path_count);
    (void)memory_.write_u32(mode_count_addr, mode_count);
    cpu_.gpr.rcx = 0x2;
    cpu_.gpr.rdx = path_count_addr;
    cpu_.gpr.r8 = path_array;
    cpu_.gpr.r9 = mode_count_addr;
    set_fastcall_arg4_6(mode_array, 0, 0);
    mgr_->impl_QueryDisplayConfig(m);
    EXPECT_EQ(cpu_.gpr.rax, 0u);
    EXPECT_EQ(memory_.read_u32(path_count_addr).value_or(0), path_count);
    EXPECT_EQ(memory_.read_u32(mode_count_addr).value_or(0), mode_count);

    // First path should be marked ACTIVE (flags at offset 68).
    EXPECT_EQ(memory_.read_u32(path_array + 68).value_or(0), 1u);
}

// GetMonitorInfoA/W(NULL, &mi): FALSE with ERROR_INVALID_MONITOR_HANDLE
// (1461), measured on Windows 11 x64. The thunk used ERROR_INVALID_GROUPNAME,
// whose constant was itself wrong (1453 = ERROR_WORKING_SET_QUOTA; the real
// ERROR_INVALID_GROUPNAME is 1209).
TEST_F(User32ExtThunkTest, GetMonitorInfoNullMonitorIsInvalidMonitorHandle) {
    Marshaler m(memory_);
    m.attach_cpu(cpu_);
    EXPECT_EQ(error_codes::ERROR_INVALID_MONITOR_HANDLE, 1461u);
    EXPECT_EQ(error_codes::ERROR_INVALID_GROUPNAME, 1209u);
    for (const char* name : {"GetMonitorInfoW", "GetMonitorInfoA"}) {
        (void)memory_.write_u32(BUF_ADDR, 40);  // sizeof(MONITORINFO)
        cpu_.gpr.rcx = 0;
        cpu_.gpr.rdx = BUF_ADDR;
        set_last_error(0xDEADu);
        find_export(name).handler(m);
        EXPECT_EQ(cpu_.gpr.rax, 0u) << name;
        EXPECT_EQ(get_last_error(), 1461u) << name;
    }
}

TEST_F(User32ExtThunkTest, GetMonitorInfoExFillsDeviceName) {
    // Learn: MONITORINFOEXW is 104 bytes (MONITORINFO + WCHAR szDevice[32]).
    // Chromium feeds that string to EnumDisplayDevicesW.
    Marshaler m(memory_);
    m.attach_cpu(cpu_);

    const GuestAddr info = BUF_ADDR;
    (void)memory_.write_u32(info, 104); // sizeof(MONITORINFOEXW)
    // Poison past the struct so a 64-byte WCHAR write into a 72-byte layout
    // would be visible if the size gate regresses.
    (void)memory_.write_u32(info + 104, 0xDEADBEEFu);
    cpu_.gpr.rcx = 0x000D0001u;
    cpu_.gpr.rdx = info;
    mgr_->impl_GetMonitorInfoW(m);
    ASSERT_EQ(cpu_.gpr.rax, 1u);
    EXPECT_EQ(memory_.read_u32(info + 104).value_or(0), 0xDEADBEEFu);

    std::string name;
    for (usize i = 0; i < 32; ++i) {
        const u16 ch = memory_.read_u16(info + 40 + i * 2).value_or(0);
        if (ch == 0) break;
        name.push_back(static_cast<char>(ch & 0xFF));
    }
    EXPECT_EQ(name, "\\\\.\\DISPLAY1");
}

TEST_F(User32ExtThunkTest, GetMonitorInfoExAFillsAnsiDeviceNameWithoutOverflow) {
    // Learn: MONITORINFOEXA is 72 bytes (MONITORINFO + CHAR szDevice[32]).
    // Writing UTF-16 here overflows into the caller's stack (TS3 after DeleteDC).
    Marshaler m(memory_);
    m.attach_cpu(cpu_);

    const GuestAddr info = BUF_ADDR;
    (void)memory_.write_u32(info, 72); // sizeof(MONITORINFOEXA)
    (void)memory_.write_u32(info + 72, 0xDEADBEEFu);
    cpu_.gpr.rcx = 0x000D0001u;
    cpu_.gpr.rdx = info;
    mgr_->impl_GetMonitorInfoA(m);
    ASSERT_EQ(cpu_.gpr.rax, 1u);
    EXPECT_EQ(memory_.read_u32(info + 72).value_or(0), 0xDEADBEEFu);

    std::string name;
    for (usize i = 0; i < 32; ++i) {
        const u8 ch = memory_.read_u8(info + 40 + i).value_or(0);
        if (ch == 0) break;
        name.push_back(static_cast<char>(ch));
    }
    EXPECT_EQ(name, "\\\\.\\DISPLAY1");
    // First dword of szDevice must be ASCII, not UTF-16 ("\\.\D..." → 0x5C5C2E5C
    // would be wrong endian; UTF-16 LE starts 5C 00 → dword 0x005C005C).
    EXPECT_NE(memory_.read_u32(info + 40).value_or(0), 0x005C005Cu);
}
