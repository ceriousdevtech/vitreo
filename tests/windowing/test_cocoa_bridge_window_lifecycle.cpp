/// @file test_cocoa_bridge_window_lifecycle.cpp
/// @brief Tests for CocoaBridge window create/destroy/visibility, guest quit and the event pump (WINDOW-003)

#include "cocoa_bridge_test_fixture.hpp"

TEST(CocoaBridgeResizeWakeTest, EndingLiveResizeWakesEachGuestQueueWithoutPosting) {
    MessageQueue queue;
    CocoaBridge bridge;
    bridge.set_message_queue(queue);
    constexpr u32 primary = 1, worker = 72;
    bridge.set_live_resize(true);
    const auto primary_before = queue.wake_generation(primary);
    const auto worker_before = queue.wake_generation(worker);
    bridge.set_live_resize(true);
    EXPECT_EQ(queue.wake_generation(primary), primary_before);
    EXPECT_EQ(queue.wake_generation(worker), worker_before);

    bridge.set_live_resize(false);
    EXPECT_FALSE(bridge.in_live_resize());
    EXPECT_TRUE(queue.wait_for_thread_wake(primary, primary_before, std::chrono::milliseconds(0)));
    EXPECT_TRUE(queue.wait_for_thread_wake(worker, worker_before, std::chrono::milliseconds(0)));
    EXPECT_TRUE(queue.empty());

    const auto worker_after = queue.wake_generation(worker);
    bridge.set_live_resize(false);
    EXPECT_EQ(queue.wake_generation(worker), worker_after);
}

TEST_F(CocoaBridgeTest, RequestGuestQuitPostsWmClose) {
    MessageQueue queue;
    bridge.set_message_queue(queue);
    WindowData data;
    data.handle = 0x500;
    data.style = WS::OVERLAPPEDWINDOW;
    data.title = L"Quit Me";
    data.rect = {100, 100, 500, 400};
    data.client_rect = {0, 0, 400, 300};
    data.visible = true;
    ASSERT_TRUE(bridge.create_window(0x500, data).is_ok());
    // A window the guest keeps hidden (a tray icon's or an IPC endpoint's) is
    // not the user's to close: WM_CLOSE destroys it, and with it the only way
    // to reach an application that stays resident.
    WindowData helper = data;
    helper.handle = 0x501;
    helper.title = L"Hidden helper";
    helper.visible = false;
    ASSERT_TRUE(bridge.create_window(0x501, helper).is_ok());

    bridge.request_guest_quit();
    EXPECT_FALSE([&] {
        MSG hidden{};
        return queue.peek(hidden, 0x501, WM::CLOSE, WM::CLOSE, PM::REMOVE);
    }());

    MSG msg{};
    ASSERT_TRUE(queue.peek(msg, 0x500, WM::CLOSE, WM::CLOSE, PM::REMOVE));
    EXPECT_EQ(msg.hwnd, 0x500);
    EXPECT_EQ(msg.message, WM::CLOSE);
    EXPECT_FALSE(queue.quit_posted());
}

// Windows never posts WM_QUIT to a process from outside: one without a window
// is asked to end (WM_QUERYENDSESSION / WM_ENDSESSION), after a moment in
// which it may turn out to be between two windows or exiting already.
TEST_F(CocoaBridgeTest, RequestGuestQuitWithoutWindowsEndsTheSession) {
    MessageQueue queue;
    bridge.set_message_queue(queue);
    int ended = 0;
    bridge.set_guest_session_end_handler([&] { ++ended; });
    bridge.request_guest_quit();
    EXPECT_EQ(ended, 0);
    EXPECT_TRUE(pump_until([&] { return ended == 1; }, 5000));
    EXPECT_FALSE(queue.quit_posted());
}

TEST_F(CocoaBridgeTest, AutomaticTerminationGuardSurvivesWindowlessInterval) {
    WindowData data;
    data.handle = 0x5A0;
    data.style = WS::OVERLAPPEDWINDOW;
    data.title = L"Transient splash";
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    ASSERT_TRUE(bridge.automatic_termination_guard_active());

    bridge.destroy_window(data.handle);

    EXPECT_EQ(bridge.native_window_count(), 0u);
    EXPECT_TRUE(bridge.automatic_termination_guard_active())
        << "the guest process remains live after its last HWND is destroyed";
}

// ============================================================================
// Window Management Stub Tests
// ============================================================================

TEST_F(CocoaBridgeTest, CreateWindowStub) {
    WindowData data;
    data.handle = 1;
    data.title  = L"Test Window";
    data.rect   = {10, 20, 810, 620};

    auto result = bridge.create_window(1, data);
    EXPECT_TRUE(result.is_ok());
    EXPECT_TRUE(bridge.has_native_window(1));
}

TEST_F(CocoaBridgeTest, DestroyWindowStub) {
    WindowData data;
    data.handle = 2;
    bridge.create_window(2, data);
    EXPECT_TRUE(bridge.has_native_window(2));

    bridge.destroy_window(2);
    EXPECT_FALSE(bridge.has_native_window(2));
}

TEST_F(CocoaBridgeTest, SetVisibleDoesNotCrash) {
    WindowData data;
    data.handle = 3;
    bridge.create_window(3, data);
    bridge.set_visible(3, true);
    bridge.set_visible(3, false);
    // No crash = pass
}

TEST_F(CocoaBridgeTest, SetVisibleOrdersWindowOnScreen) {
    // ShowWindow must display the HWND (Learn SW_SHOW). An empty guest rect is
    // treated as off-monitor and stays orderOut; a real client rect must appear
    // even when makeKeyAndOrderFront cannot activate the process.
    WindowData data;
    data.handle = 240;
    data.rect = {80, 60, 80 + 400, 60 + 300};
    data.client_rect = {0, 0, 400, 300};
    data.visible = false;
    ASSERT_TRUE(bridge.create_window(240, data).is_ok());
    EXPECT_FALSE(bridge.native_window_is_visible(240));
    bridge.set_visible(240, true);
    EXPECT_TRUE(bridge.native_window_is_visible(240));
    bridge.set_visible(240, false);
    EXPECT_FALSE(bridge.native_window_is_visible(240));
}

TEST_F(CocoaBridgeTest, OffMonitorWindowIsNotPresented) {
    // Win32 does not display a HWND whose rect misses every monitor.
    // AppKit's setFrame:display:YES plus constrainFrameRect would otherwise
    // clamp parked installer pages onto the desktop as chromeless rectangles.
    WindowData data;
    data.handle = 260;
    data.rect = {80, 60, 80 + 400, 60 + 300};
    data.client_rect = {0, 0, 400, 300};
    data.visible = false;
    ASSERT_TRUE(bridge.create_window(260, data).is_ok());
    bridge.set_visible(260, true);
    ASSERT_TRUE(bridge.native_window_is_visible(260));

    bridge.set_frame(260, Rect{20000, 100, 20400, 400});
    EXPECT_FALSE(bridge.native_window_is_visible(260));
}

TEST_F(CocoaBridgeTest, ShowingHiddenBorderlessGpuWindowRequestsSpace) {
    const auto monitor = bridge.get_primary_monitor_info();
    ASSERT_GT(monitor.right, monitor.left);
    ASSERT_GT(monitor.bottom, monitor.top);

    WindowData data;
    data.handle = 0x5a1;
    data.style = WS::POPUP;
    data.rect = {monitor.left, monitor.top, monitor.right, monitor.bottom};
    data.client_rect = {0, 0, monitor.right - monitor.left, monitor.bottom - monitor.top};
    data.visible = false;
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    ASSERT_NE(bridge.native_presentation_view(data.handle), nullptr);
    EXPECT_FALSE(bridge.native_window_is_resizable(data.handle));

    bridge.set_visible(data.handle, true);
    EXPECT_TRUE(bridge.native_window_is_resizable(data.handle))
        << "requesting a native Space enables AppKit's fullscreen resize mask";
    bridge.set_visible(data.handle, false);
    EXPECT_FALSE(bridge.native_window_is_visible(data.handle));
}

TEST_F(CocoaBridgeTest, NativeWindowCount) {
    EXPECT_EQ(bridge.native_window_count(), 0u);

    WindowData d1;
    d1.handle = 10;
    bridge.create_window(10, d1);
    EXPECT_EQ(bridge.native_window_count(), 1u);

    WindowData d2;
    d2.handle = 11;
    bridge.create_window(11, d2);
    EXPECT_EQ(bridge.native_window_count(), 2u);

    bridge.destroy_window(10);
    EXPECT_EQ(bridge.native_window_count(), 1u);
}

TEST_F(CocoaBridgeTest, PumpEventsNoOp) {
    MessageQueue queue;
    bridge.pump_events(queue);
    EXPECT_TRUE(queue.empty());
}

TEST_F(CocoaBridgeTest, ArmedWakeSurvivesInterveningEventPump) {
    WindowData data{};
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {0, 0, 100, 100};
    ASSERT_TRUE(bridge.create_window(0x510, data).is_ok());
    MessageQueue queue;
    bridge.pump_events(queue);
    bridge.set_main_thread_parked(true);
    bridge.wake_main_runloop();
    // The native thread can service another pump before the guest's queued
    // wait block starts. Dequeuing the event must not lose the armed wake.
    bridge.pump_events(queue);
    const auto start = std::chrono::steady_clock::now();
    // Incidental native startup events may end one read. The armed signal
    // must continue to prevent parking until the guest re-probes/disarms.
    for (int i = 0; i < 3; ++i) bridge.wait_events(queue, 500);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    bridge.set_main_thread_parked(false);
    EXPECT_LT(elapsed, std::chrono::milliseconds(150));
    EXPECT_FALSE(vtr_main_wake_pending());
    bridge.set_main_thread_parked(true);
    EXPECT_FALSE(vtr_main_wake_pending());
    bridge.set_main_thread_parked(false);
}

TEST_F(CocoaBridgeTest, NativeSendCompletionInterruptsEventWait) {
    WindowData data{};
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {0, 0, 100, 100};
    ASSERT_TRUE(bridge.create_window(0x511, data).is_ok());
    MessageQueue queue;
    queue.set_host_wake([&] { bridge.wake_main_runloop(); });
    bridge.pump_events(queue);
    for (int round = 0; round < 5; ++round) {
        std::promise<void> waiting;
        auto started = waiting.get_future();
        std::thread receiver([&] {
            started.wait();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            queue.dispatch_sent_messages(2);
        });
        bool notified = false;
        const auto start = std::chrono::steady_clock::now();
        const auto result = queue.send_to_thread(0, 2, [] { return 42u; }, [&](std::function<bool()> ready) {
            if (!notified) { notified = true; waiting.set_value(); }
            return bridge.wait_events(queue, 500, std::move(ready));
        });
        receiver.join();
        EXPECT_EQ(result, 42u);
        EXPECT_LT(std::chrono::steady_clock::now() - start,
                  std::chrono::milliseconds(200));
    }
    const auto start = std::chrono::steady_clock::now();
    const auto result = queue.send_to_thread(0, 2, [] { return 73u; },
        [&](std::function<bool()> ready) {
            // Completion happens after the queue's first readiness check,
            // but before the native wait has registered wake interest.
            std::thread receiver([&] { queue.dispatch_sent_messages(2); });
            receiver.join();
            bridge.pump_events(queue);
            return bridge.wait_events(queue, 500, std::move(ready));
        });
    EXPECT_EQ(result, 73u);
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(200));
}

// The host wake follows the thread waiting in the run loop, not the primary
// thread id: a post to a secondary guest thread (9) ends its native wait as
// promptly as one to the primary (1), and well inside GetMessage's 1 s cap.
TEST_F(CocoaBridgeTest, PostToTheHostParkedThreadInterruptsEventWait) {
    WindowData data{};
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {0, 0, 100, 100};
    ASSERT_TRUE(bridge.create_window(0x512, data).is_ok());
    MessageQueue queue;
    queue.set_host_wake([&] { bridge.wake_main_runloop(); });
    bridge.pump_events(queue);
    for (const u32 tid : {9u, 1u}) {
        {
            const MessageQueue::HostParkScope park(queue, tid);
            const u64 generation = queue.wake_generation(tid);
            std::thread poster([&queue, tid] {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                MSG msg{};
                msg.message = 0x0401;
                msg.target_thread_id = tid;
                EXPECT_TRUE(queue.post(msg));
            });
            const auto start = std::chrono::steady_clock::now();
            bridge.wait_events(queue, 1000, [&queue, tid, generation] {
                return queue.wake_generation(tid) != generation;
            });
            const auto elapsed = std::chrono::steady_clock::now() - start;
            poster.join();
            EXPECT_NE(queue.wake_generation(tid), generation) << "tid " << tid;
            EXPECT_LT(elapsed, std::chrono::milliseconds(500)) << "tid " << tid;
        }
        {
            // Posted after the generation is read, before the native wait.
            const MessageQueue::HostParkScope park(queue, tid);
            const u64 generation = queue.wake_generation(tid);
            MSG msg{};
            msg.message = 0x0402;
            msg.target_thread_id = tid;
            ASSERT_TRUE(queue.post(msg));
            const auto start = std::chrono::steady_clock::now();
            bridge.wait_events(queue, 1000, [&queue, tid, generation] {
                return queue.wake_generation(tid) != generation;
            });
            EXPECT_LT(std::chrono::steady_clock::now() - start,
                      std::chrono::milliseconds(500)) << "tid " << tid;
        }
        queue.clear();
    }
}

// A worker's wait hops to the main thread. While the main thread is inside
// its own native wait the hop is serviced there, nested in that wait's
// native dispatch, and is refused: it returns false at once, so the
// worker's caller (the modal dialog loop) must wait on its own wake.
TEST_F(CocoaBridgeTest, WorkerWaitInsideTheMainThreadsWaitReportsNotWaited) {
    WindowData data{};
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {0, 0, 100, 100};
    ASSERT_TRUE(bridge.create_window(0x514, data).is_ok());
    MessageQueue queue;
    queue.set_host_wake([&] { bridge.wake_main_runloop(); });
    bridge.pump_events(queue);
    std::atomic<bool> worker_done{false};
    bool worker_waited = true;
    std::chrono::steady_clock::duration worker_elapsed{};
    std::thread worker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        const auto start = std::chrono::steady_clock::now();
        worker_waited = bridge.wait_events(queue, 300, [] { return false; });
        worker_elapsed = std::chrono::steady_clock::now() - start;
        worker_done = true;
        MSG msg{};
        msg.message = 0x0403;
        msg.target_thread_id = 1;
        EXPECT_TRUE(queue.post(msg));
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!worker_done.load() && std::chrono::steady_clock::now() < deadline) {
        const MessageQueue::HostParkScope park(queue, 1);
        const u64 generation = queue.wake_generation(1);
        if (worker_done.load()) break;
        bridge.wait_events(queue, 1000, [&queue, generation] {
            return queue.wake_generation(1) != generation;
        });
    }
    worker.join();
    EXPECT_FALSE(worker_waited);
    EXPECT_LT(worker_elapsed, std::chrono::milliseconds(150));
    queue.clear();
}

// SendMessage from a secondary guest thread waiting in the run loop: the
// reply wakes that thread's native wait.
TEST_F(CocoaBridgeTest, SendReplyInterruptsASecondaryThreadsEventWait) {
    WindowData data{};
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {0, 0, 100, 100};
    ASSERT_TRUE(bridge.create_window(0x513, data).is_ok());
    MessageQueue queue;
    queue.set_host_wake([&] { bridge.wake_main_runloop(); });
    bridge.pump_events(queue);
    std::promise<void> waiting;
    auto started = waiting.get_future();
    std::thread receiver([&] {
        started.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        queue.dispatch_sent_messages(2);
    });
    bool notified = false;
    const auto start = std::chrono::steady_clock::now();
    const auto result = queue.send_to_thread(9, 2, [] { return 42u; },
        [&](std::function<bool()> ready) {
            EXPECT_TRUE(queue.host_parked(9));
            if (!notified) { notified = true; waiting.set_value(); }
            return bridge.wait_events(queue, 1000, std::move(ready));
        });
    receiver.join();
    EXPECT_EQ(result, 42u);
    EXPECT_FALSE(queue.host_parked(9));
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(500));
}
