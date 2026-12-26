/// @file test_nested_host_wait.mm
/// @brief Main-thread GetMessage, MsgWaitForMultipleObjects and SendMessage
/// called inside the main thread's own native wait. The run loop refuses
/// their wait there (its native dispatch is already held), so each waits on
/// its own wake source: it parks instead of spinning and is woken promptly by
/// a post, a SetEvent or the reply.

#import <Cocoa/Cocoa.h>
#include <gtest/gtest.h>
#include <mach/mach.h>
#include <pthread.h>
#include <vitreo/common.hpp>
#include <windowing/cocoa/objc_helpers.h>
#include <winapi/user32/user32_ext.hpp>
#include <winapi/user32/messages/message_loop.hpp>
#include <winapi/user32/messages/message_send.hpp>
#include <winapi/user32/painting/painting.hpp>
#include <winapi/user32/classes/window_class.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/system/ntdll/sync/missed_wake_audit.hpp>
#include <winapi/system/ntdll/sync/sync.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/sync/ntsync.hpp>
#include <capsule/vfs/vfs.hpp>
#include "../../support/switches_testing.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::windowing;
using namespace std::chrono_literals;

namespace {

constexpr u32 kWmUser = 0x0400;
constexpr u32 kPrimary = 1;
constexpr auto kWindow = 100ms;
/// Main-thread CPU allowed over kWindow while the nested wait is parked; a
/// wait that re-loops at once burns all of it.
constexpr double kParkedCpuMs = 30.0;
constexpr auto kPromptWake = 50ms;

double thread_cpu_ms(mach_port_t thread) {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO,
                    reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
        return 0.0;
    }
    return (info.user_time.seconds + info.system_time.seconds) * 1000.0 +
           (info.user_time.microseconds + info.system_time.microseconds) / 1000.0;
}

/// Aborts the test binary if a test is still running after kBudget: a nested
/// wait that never returns blocks the main thread, so it cannot fail itself.
class Watchdog {
public:
    static constexpr auto kBudget = 9s;
    Watchdog() : m_thread([this] {
        std::unique_lock lock(m_mutex);
        if (!m_cv.wait_for(lock, kBudget, [this] { return m_done; })) {
            std::fprintf(stderr, "watchdog: NestedHostWaitTest hung for %llds\n",
                         static_cast<long long>(kBudget.count()));
            std::abort();
        }
    }) {}
    ~Watchdog() {
        {
            std::lock_guard lock(m_mutex);
            m_done = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_done = false;
    std::thread m_thread;
};

class NestedHostWaitTest : public ::testing::Test {
protected:
    static constexpr GuestAddr MEM_BASE = 0x1000;
    static constexpr GuestAddr STACK_BASE = 0x80000;

    void SetUp() override {
        watchdog_ = std::make_unique<Watchdog>();
        (void)memory_.map_region(MEM_BASE, 0x10000, MemoryProtection::ReadWrite);
        (void)memory_.map_region(STACK_BASE, 0x10000, MemoryProtection::ReadWrite);
        ext_ = std::make_unique<User32ExtManager>(
            memory_, vfs_, hwnd_mgr_, class_mgr_, bridge_, queue_);
        mlm_ = std::make_unique<MessageLoopManager>(hwnd_mgr_, queue_, bridge_);
        mlm_->set_user32_ext_manager(ext_.get());
        mlm_->set_painting_manager(&paint_);
        mlm_->set_sync_manager(&sync_);
        ext_->set_message_loop_manager(mlm_.get());
        ext_->set_painting_manager(&paint_);
        msm_ = std::make_unique<MessageSendManager>(hwnd_mgr_, queue_, bridge_);
        msm_->set_wndproc_callback([](HWND, u32, u64, u64, u64) -> u64 { return 0; });
        previous_tid_ = ThreadManager::get_current_thread_id_static();
        ThreadManager::set_current_thread_id(kPrimary);
        main_thread_ = pthread_mach_thread_np(pthread_self());
        // The wiring RuntimeContext installs.
        queue_.set_host_wake([this] { bridge_.wake_main_runloop(); });
        ntsync::global().set_host_wake([this] { bridge_.wake_main_runloop(); });
        sync_.set_wait_park_arm([this](bool parked) { bridge_.set_main_thread_parked(parked); });
        reset_missed_wake_counts();
        ASSERT_TRUE(missed_wake_audit_enabled());

        WindowData data{};
        data.title = L"nested host wait";
        data.wndproc = 0x401000;
        data.parent = HWND_DESKTOP;
        data.owner_thread_id = kPrimary;
        data.style = WS::OVERLAPPEDWINDOW;
        data.rect = {0, 0, 100, 100};
        native_ = hwnd_mgr_.create(data);
        ASSERT_TRUE(bridge_.create_window(native_, *hwnd_mgr_.find(native_)).is_ok());
        ASSERT_TRUE(bridge_.is_app_launched());
        bridge_.pump_events(queue_);
    }

    void TearDown() override {
        if (native_ != NULL_HWND) bridge_.destroy_window(native_);
        queue_.begin_shutdown();
        for (auto& t : threads_) {
            if (t.joinable()) t.join();
        }
        ntsync::global().set_host_wake(nullptr);
        reset_missed_wake_counts();
        ThreadManager::set_current_thread_id(previous_tid_);
        watchdog_.reset();
    }

    static u64 missed_total() {
        u64 total = 0;
        for (u32 i = 0; i < kMissedWakeSourceCount; ++i) {
            total += missed_wake_count(static_cast<MissedWakeSource>(i));
        }
        return total;
    }

    /// Runs @p nested on the main thread inside the main thread's own native
    /// wait: a worker's main-thread block, serviced by that wait. Returns once
    /// @p nested has finished.
    void run_nested_in_primary_wait(std::function<void()> nested) {
        std::atomic<bool> done{false};
        std::function<void()>* body = &nested;
        std::thread hopper([&, body] {
            // Queued only once the main thread is inside nextEvent.
            std::this_thread::sleep_for(50ms);
            vtr_run_on_main_sync(^{ (*body)(); });
            done = true;
            queue_.notify_thread(kPrimary, 0);
        });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!done.load() && std::chrono::steady_clock::now() < deadline) {
            const MessageQueue::HostParkScope park(queue_, kPrimary);
            const u64 generation = queue_.wake_generation(kPrimary);
            if (done.load()) break;
            (void)bridge_.wait_events(queue_, 1000, [&] {
                return done.load() || queue_.wake_generation(kPrimary) != generation;
            });
        }
        if (!done.load()) ADD_FAILURE() << "the nested call did not return in 5 s";
        // The hop may still be queued; keep the run loop serviced so the
        // hopper can finish (the watchdog bounds this).
        while (!done.load()) bridge_.service_main_runloop(10);
        hopper.join();
    }

    /// Inside the nested call: the run loop refuses a wait here. Then empty
    /// the queue of what creating the native window posted.
    void expect_refused_and_drain() {
        EXPECT_FALSE(bridge_.wait_events(queue_, 1, [] { return true; }));
        MSG msg{};
        for (int i = 0; i < 64 && mlm_->peek_message(msg, 0, 0, 0, PM::REMOVE); ++i) {}
    }

    /// Once @p entered, waits kWindow while the nested wait parks, records the
    /// main thread's CPU over it, then fires @p wake and records when.
    std::thread start_controller(std::atomic<bool>& entered, double& cpu_ms,
                                 std::chrono::steady_clock::time_point& woke_at,
                                 std::function<void()> wake) {
        return std::thread([this, &entered, &cpu_ms, &woke_at, wake] {
            while (!entered.load()) std::this_thread::sleep_for(1ms);
            std::this_thread::sleep_for(30ms);
            const double cpu0 = thread_cpu_ms(main_thread_);
            std::this_thread::sleep_for(kWindow);
            cpu_ms = thread_cpu_ms(main_thread_) - cpu0;
            woke_at = std::chrono::steady_clock::now();
            wake();
        });
    }

    switches::test_seam::ScopedSwitchOverride audit_{
        switches::ntdll::missed_wake_audit, "1"};
    GuestMemory memory_;
    capsule::Vfs vfs_;
    HwndManager hwnd_mgr_;
    WindowClassManager class_mgr_;
    CocoaBridge bridge_;
    MessageQueue queue_;
    PaintingManager paint_{&hwnd_mgr_};
    HandleTable handles_;
    SyncManager sync_{handles_};
    std::unique_ptr<User32ExtManager> ext_;
    std::unique_ptr<MessageLoopManager> mlm_;
    std::unique_ptr<MessageSendManager> msm_;
    mach_port_t main_thread_ = MACH_PORT_NULL;
    HWND native_ = NULL_HWND;
    u32 previous_tid_ = 0;
    std::vector<std::thread> threads_;
    std::unique_ptr<Watchdog> watchdog_;
};

TEST_F(NestedHostWaitTest, GetMessageParksAndWakesOnAPost) {
    std::atomic<bool> entered{false};
    double cpu_ms = 0;
    std::chrono::steady_clock::time_point posted_at{}, returned_at{};
    u64 parks = 0;
    std::thread controller = start_controller(entered, cpu_ms, posted_at, [this] {
        MSG msg{};
        msg.message = kWmUser + 1;
        msg.target_thread_id = kPrimary;
        EXPECT_TRUE(queue_.post(msg));
    });
    MSG got{};
    bool result = false;
    run_nested_in_primary_wait([&] {
        expect_refused_and_drain();
        const u64 parks_before = queue_.thread_wait_count();
        entered = true;
        result = mlm_->get_message(got);
        returned_at = std::chrono::steady_clock::now();
        parks = queue_.thread_wait_count() - parks_before;
    });
    controller.join();
    EXPECT_TRUE(result);
    EXPECT_EQ(got.message, kWmUser + 1);
    EXPECT_LT(cpu_ms, kParkedCpuMs);
    // About one park per 16 ms slice over the ~130 ms the call was blocked.
    EXPECT_GE(parks, 3u);
    EXPECT_LE(parks, 30u);
    EXPECT_LT(returned_at - posted_at, kPromptWake);
    EXPECT_EQ(missed_total(), 0u);
}

TEST_F(NestedHostWaitTest, MsgWaitParksAndWakesOnSetEvent) {
    const winapi::Handle ev = sync_.create_event(/*manual_reset=*/false,
                                         /*initial_state=*/false, "");
    ASSERT_NE(ev, 0u);
    const u32 handle = static_cast<u32>(ev);
    std::atomic<bool> entered{false};
    double cpu_ms = 0;
    std::chrono::steady_clock::time_point set_at{}, returned_at{};
    std::thread controller = start_controller(entered, cpu_ms, set_at, [this, ev] {
        EXPECT_TRUE(sync_.set_event(ev));
    });
    u32 result = 0xFFFFFFFFu;
    run_nested_in_primary_wait([&] {
        expect_refused_and_drain();
        entered = true;
        result = mlm_->msg_wait_for_multiple_objects(
            &handle, 1, /*wait_all=*/false, 5000, QS::ALLINPUT,
            /*alertable=*/false, /*input_available=*/false);
        returned_at = std::chrono::steady_clock::now();
    });
    controller.join();
    EXPECT_EQ(result, 0u);  // WAIT_OBJECT_0
    EXPECT_LT(cpu_ms, kParkedCpuMs);
    EXPECT_LT(returned_at - set_at, kPromptWake);
    EXPECT_EQ(missed_total(), 0u);
}

TEST_F(NestedHostWaitTest, MsgWaitParksAndWakesOnAPost) {
    const winapi::Handle ev = sync_.create_event(/*manual_reset=*/false,
                                         /*initial_state=*/false, "");
    ASSERT_NE(ev, 0u);
    const u32 handle = static_cast<u32>(ev);
    std::atomic<bool> entered{false};
    double cpu_ms = 0;
    std::chrono::steady_clock::time_point posted_at{}, returned_at{};
    std::thread controller = start_controller(entered, cpu_ms, posted_at, [this] {
        MSG msg{};
        msg.message = kWmUser + 2;
        msg.target_thread_id = kPrimary;
        EXPECT_TRUE(queue_.post(msg));
    });
    u32 result = 0xFFFFFFFFu;
    run_nested_in_primary_wait([&] {
        expect_refused_and_drain();
        entered = true;
        result = mlm_->msg_wait_for_multiple_objects(
            &handle, 1, /*wait_all=*/false, 5000, QS::ALLINPUT,
            /*alertable=*/false, /*input_available=*/false);
        returned_at = std::chrono::steady_clock::now();
    });
    controller.join();
    EXPECT_EQ(result, 1u);  // WAIT_OBJECT_0 + nCount: input is queued
    EXPECT_LT(cpu_ms, kParkedCpuMs);
    EXPECT_LT(returned_at - posted_at, kPromptWake);
    EXPECT_EQ(missed_total(), 0u);
}

TEST_F(NestedHostWaitTest, SendMessageParksAndWakesOnTheReply) {
    constexpr u32 kReceiver = 7;
    WindowData data{};
    data.title = L"r";
    data.wndproc = 0x401000;
    data.parent = HWND_DESKTOP;
    data.owner_thread_id = kReceiver;
    const HWND target = hwnd_mgr_.create(data);
    std::atomic<bool> release{false};
    std::chrono::steady_clock::time_point replied_at{}, returned_at{};
    msm_->set_wndproc_callback([&](HWND, u32 msg, u64, u64, u64) -> u64 {
        if (msg != kWmUser + 9) return 0;
        while (!release.load()) std::this_thread::sleep_for(1ms);
        replied_at = std::chrono::steady_clock::now();
        return 42;
    });
    threads_.emplace_back([this] {
        ThreadManager::set_current_thread_id(kReceiver);
        MSG msg{};
        while (mlm_->get_message(msg)) {}
    });
    std::atomic<bool> entered{false};
    double cpu_ms = 0;
    std::chrono::steady_clock::time_point released_at{};
    std::thread controller = start_controller(entered, cpu_ms, released_at, [&release] { release = true; });
    u64 result = 0;
    run_nested_in_primary_wait([&] {
        expect_refused_and_drain();
        entered = true;
        result = msm_->send_message(target, kWmUser + 9, 0, 0);
        returned_at = std::chrono::steady_clock::now();
    });
    controller.join();
    EXPECT_EQ(result, 42u);
    EXPECT_LT(cpu_ms, kParkedCpuMs);
    EXPECT_LT(returned_at - replied_at, kPromptWake);
    EXPECT_EQ(missed_total(), 0u);
    queue_.post_quit(0, kReceiver);
}

} // namespace
