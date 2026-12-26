// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
//
// WH_KEYBOARD_LL / WH_MOUSE_LL. Expected values: Learn LowLevelKeyboardProc
// and the winoracle rows in tools/oracle_probe/lowlevel_hook_probe.expected
// (named in each test).
#include <gtest/gtest.h>
#include <vitreo/common.hpp>
#include <winapi/user32/user32_ext.hpp>
#include <winapi/user32/classes/window_class.hpp>
#include <winapi/core/marshaler.hpp>
#include <winapi/system/ntdll/error/error.hpp>
#include <winapi/system/ntdll/thread/thread.hpp>
#include <winapi/kernel32/process/process.hpp>
#include <core/memory/guest_memory.hpp>
#include <core/cpu/state/cpu_state.hpp>
#include <capsule/vfs/vfs.hpp>
#include <windowing/model/hwnd_manager.hpp>
#include <windowing/cocoa/cocoa_bridge.hpp>
#include <windowing/messages/message_queue.hpp>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::user32;
using namespace vitreo::windowing;
using namespace std::chrono_literals;

namespace {

constexpr int kKeyboardLl = 13;
constexpr int kMouseLl = 14;
constexpr u32 kHome = 0x24;
using Clock = std::chrono::steady_clock;

class LowLevelHookTest : public ::testing::Test {
protected:
    using Hook = std::function<u64(u64 wparam, GuestAddr lparam)>;

    /// A guest thread: installs one hook, then retrieves messages or not.
    struct HookThread {
        std::thread thread;
        std::atomic<bool> pump{true};
        std::atomic<bool> stop{false};
        std::atomic<bool> ready{false};
        std::atomic<int> calls{0};
        std::atomic<int> wrong_thread{0};
        u32 tid = 0;
        u32 handle = 0;
    };

    void SetUp() override {
        (void)memory_.map_region(0x80000, 0x100000, MemoryProtection::ReadWrite);
        ext_ = std::make_unique<User32ExtManager>(memory_, vfs_, hwnd_mgr_, class_mgr_,
                                                  bridge_, queue_);
        ext_->set_process_manager(&process_mgr_);
        ext_->set_is_64bit(true);
        ext_->install_low_level_input_filter();
        ext_->set_guest_call([this](GuestAddr proc, const u64* args, usize, bool) -> u64 {
            return hooks_.at(proc)(args[1], static_cast<GuestAddr>(args[2]));
        });
        previous_tid_ = ThreadManager::get_current_thread_id_static();
        ThreadManager::set_current_thread_id(kSelf);
        WindowData data{};
        data.wndproc = 0x401000;
        data.owner_thread_id = kSelf;
        data.style = WS::VISIBLE;
        data.visible = true;
        window_ = hwnd_mgr_.create(data);
    }

    void TearDown() override {
        for (auto& t : threads_) {
            t->stop = true;
            if (t->thread.joinable()) t->thread.join();
        }
        queue_.begin_shutdown();
        ext_.reset();
        ThreadManager::set_current_thread_id(previous_tid_);
    }

    u64 call(void (User32ExtManager::*fn)(Marshaler&), u64 a0, u64 a1 = 0, u64 a2 = 0,
             u64 a3 = 0) {
        cpu::CpuState cpu;
        cpu.mode = cpu::CpuMode::Long;
        cpu.gpr.rsp = 0x80800 + 0x1000 * (ThreadManager::get_current_thread_id_static() % 64);
        cpu.gpr.rcx = a0;
        cpu.gpr.rdx = a1;
        cpu.gpr.r8 = a2;
        cpu.gpr.r9 = a3;
        Marshaler m(memory_);
        m.attach_cpu(cpu);
        (ext_.get()->*fn)(m);
        return cpu.gpr.rax;
    }

    u64 call_next(u64 wparam, GuestAddr lparam) {
        return call(&User32ExtManager::impl_CallNextHookEx, 0, 0, wparam, lparam);
    }

    HookThread& install(u32 tid, bool pump, Hook body, int type = kKeyboardLl) {
        threads_.push_back(std::make_unique<HookThread>());
        HookThread& t = *threads_.back();
        t.tid = tid;
        t.pump = pump;
        const GuestAddr proc = 0x500000 + 0x100 * tid;
        hooks_[proc] = [&t, body = std::move(body)](u64 w, GuestAddr l) {
            ++t.calls;
            if (ThreadManager::get_current_thread_id_static() != t.tid) ++t.wrong_thread;
            return body(w, l);
        };
        t.thread = std::thread([this, &t, proc, type] {
            ThreadManager::set_current_thread_id(t.tid);
            t.handle = static_cast<u32>(call(&User32ExtManager::impl_SetWindowsHookExW,
                                             static_cast<u64>(type), proc, 0x400000, 0));
            t.ready = true;
            while (!t.stop) {
                if (t.pump) (void)queue_.dispatch_sent_messages(t.tid);
                std::this_thread::sleep_for(1ms);
            }
        });
        while (!t.ready) std::this_thread::sleep_for(1ms);
        EXPECT_NE(t.handle, 0u);
        return t;
    }

    MSG key(bool up, u32 vk = kHome, u32 scan = 0x47, bool extended = true) {
        MSG msg{};
        msg.hwnd = window_;
        msg.message = up ? WM::KEYUP : WM::KEYDOWN;
        msg.wParam = vk;
        msg.lParam = 1u | (u64{scan} << 16) | (extended ? 1ull << 24 : 0) |
                     (up ? (1ull << 30) | (1ull << 31) : 0);
        msg.time = 77;
        return msg;
    }

    /// Milliseconds until @p message is queued for the window, or -1.
    i64 wait_for(u32 message, std::chrono::milliseconds limit = 2000ms) {
        const auto start = Clock::now();
        while (Clock::now() - start < limit) {
            MSG msg{};
            if (queue_.peek(msg, window_, message, message, true)) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                           Clock::now() - start).count();
            }
            std::this_thread::sleep_for(1ms);
        }
        return -1;
    }

    static constexpr u32 kSelf = 5;
    GuestMemory memory_;
    capsule::Vfs vfs_;
    HwndManager hwnd_mgr_;
    WindowClassManager class_mgr_;
    CocoaBridge bridge_;
    MessageQueue queue_;
    ProcessManager process_mgr_;
    std::unique_ptr<User32ExtManager> ext_;
    std::map<GuestAddr, Hook> hooks_;
    std::vector<std::unique_ptr<HookThread>> threads_;
    HWND window_ = NULL_HWND;
    u32 previous_tid_ = 0;
};

// pump key: down=1 up=1 hook=2 class=prompt.
TEST_F(LowLevelHookTest, AnsweredKeyReachesTheWindowAtOnce) {
    auto& t = install(10, true, [this](u64 w, GuestAddr l) { return call_next(w, l); });
    queue_.post_input(key(false));
    queue_.post_input(key(true));
    const i64 down = wait_for(WM::KEYDOWN);
    EXPECT_GE(down, 0);
    EXPECT_LT(down, 150);
    EXPECT_GE(wait_for(WM::KEYUP), 0);
    EXPECT_EQ(t.calls, 2);
    EXPECT_EQ(t.wrong_thread, 0);
}

// eat: down=0 up=0 hook=2.
TEST_F(LowLevelHookTest, NonzeroAnswerKeepsTheKeyFromTheWindow) {
    auto& t = install(10, true, [](u64, GuestAddr) { return 1u; });
    queue_.post_input(key(false));
    EXPECT_EQ(wait_for(WM::KEYDOWN, 600ms), -1);
    EXPECT_EQ(t.calls, 1);
}

// no_pump: down=1 up=1 hook=0 class=timeout (~312 ms); late_hook=0;
// after_resume hook=2.
TEST_F(LowLevelHookTest, KeyIsDeliveredWhenTheHookThreadDoesNotRetrieveMessages) {
    auto& t = install(10, false, [](u64, GuestAddr) { return 1u; });
    queue_.post_input(key(false));
    const i64 down = wait_for(WM::KEYDOWN);
    EXPECT_GE(down, 280);
    EXPECT_LT(down, 900);
    // The abandoned call never runs, even once the thread retrieves again.
    t.pump = true;
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(t.calls, 0);
    // The hook is still installed.
    queue_.post_input(key(true));
    EXPECT_EQ(wait_for(WM::KEYUP, 600ms), -1);
    EXPECT_EQ(t.calls, 1);
}

// slow_600: down=1 class=timeout; the late answer does not matter.
TEST_F(LowLevelHookTest, LateAnswerIsIgnored) {
    install(10, true, [](u64, GuestAddr) {
        std::this_thread::sleep_for(600ms);
        return 1u;
    });
    queue_.post_input(key(false));
    const i64 down = wait_for(WM::KEYDOWN);
    EXPECT_GE(down, 280);
    EXPECT_LT(down, 590);
}

// no_pump key 7 on: class=prompt once the thread has been hung for 5 s.
TEST_F(LowLevelHookTest, HungHookThreadIsSkippedWithoutWaiting) {
    install(10, false, [](u64, GuestAddr) { return 1u; });
    queue_.post_input(key(false));
    EXPECT_GE(wait_for(WM::KEYDOWN), 280);
    std::this_thread::sleep_for(5000ms);
    queue_.post_input(key(true));
    const i64 up = wait_for(WM::KEYUP);
    EXPECT_GE(up, 0);
    EXPECT_LT(up, 150);
}

// LowLevelHooksTimeout is honoured, and capped at 1000 ms (Learn).
TEST_F(LowLevelHookTest, TimeoutComesFromTheRegistryValueCappedAtOneSecond) {
    install(10, false, [](u64, GuestAddr) { return 1u; });
    ext_->set_low_level_hooks_timeout(50);
    queue_.post_input(key(false));
    EXPECT_LT(wait_for(WM::KEYDOWN), 250);
    ext_->set_low_level_hooks_timeout(60000);
    queue_.post_input(key(true));
    const i64 up = wait_for(WM::KEYUP);
    EXPECT_GE(up, 950);
    EXPECT_LT(up, 1500);
}

// chain both_ok: older=1 newer=1 wrong_thread=0; older_eats: next_ret=7 down=0.
TEST_F(LowLevelHookTest, EachHookRunsOnItsOwnThread) {
    auto& older = install(10, true, [](u64, GuestAddr l) { return l != 0 ? 7u : 0u; });
    std::atomic<u64> next{0};
    auto& newer = install(11, true, [&](u64 w, GuestAddr l) {
        next = call_next(w, l);
        return next.load();
    });
    queue_.post_input(key(false));
    EXPECT_EQ(wait_for(WM::KEYDOWN, 600ms), -1);
    EXPECT_EQ(older.calls, 1);
    EXPECT_EQ(newer.calls, 1);
    EXPECT_EQ(older.wrong_thread, 0);
    EXPECT_EQ(newer.wrong_thread, 0);
    EXPECT_EQ(next, 7u);
}

// chain newer_dead / newer_dead_older_eats: down=1 older=0 steps=1.
TEST_F(LowLevelHookTest, TimeoutDoesNotTryTheOlderHook) {
    auto& older = install(10, true, [](u64, GuestAddr) { return 7u; });
    install(11, false, [](u64, GuestAddr) { return 0u; });
    queue_.post_input(key(false));
    const i64 down = wait_for(WM::KEYDOWN);
    EXPECT_GE(down, 280);
    EXPECT_LT(down, 590);
    EXPECT_EQ(older.calls, 0);
}

// chain older_dead: down=1 next_ret=0.
TEST_F(LowLevelHookTest, CallNextHookExReadsZeroWhenTheOlderHookDoesNotAnswer) {
    install(10, false, [](u64, GuestAddr) { return 7u; });
    std::atomic<u64> next{99};
    install(11, true, [&](u64 w, GuestAddr l) {
        next = call_next(w, l);
        return next.load();
    });
    queue_.post_input(key(false));
    EXPECT_GE(wait_for(WM::KEYDOWN), 280);
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(next, 0u);
}

// Input without a hook of its own keeps its place behind a held event.
TEST_F(LowLevelHookTest, LaterInputWaitsBehindAHeldKey) {
    install(10, false, [](u64, GuestAddr) { return 0u; });
    queue_.post_input(key(false));
    MSG button{};
    button.hwnd = window_;
    button.message = WM::LBUTTONDOWN;
    queue_.post_input(button);
    MSG early{};
    EXPECT_FALSE(queue_.peek(early, window_, 0, 0, true));
    ASSERT_GE(wait_for(WM::LBUTTONDOWN), 280);
    EXPECT_GE(wait_for(WM::KEYDOWN, 10ms), 0);
}

struct Fields {
    u32 message, vk, scan, flags, time;
    u64 extra;
};

// home_ext, shift_*, ctrl_*, menu*, rctrl.
TEST_F(LowLevelHookTest, KeyboardStructureMatchesWindows) {
    std::mutex mutex;
    std::vector<Fields> seen;
    install(10, true, [&](u64 w, GuestAddr l) {
        std::lock_guard lock(mutex);
        seen.push_back({static_cast<u32>(w), memory_.read_u32(l).value(),
                        memory_.read_u32(l + 4).value(), memory_.read_u32(l + 8).value(),
                        memory_.read_u32(l + 12).value(), memory_.read_u32(l + 16).value()});
        return 1u;
    });
    const auto send = [&](MSG msg, bool injected, u64 extra, bool alt, bool system) {
        msg.injected = injected;
        msg.extra_info = extra;
        if (alt) msg.lParam |= 1ull << 29;
        if (system) msg.message += 4;  // WM_SYSKEYDOWN / WM_SYSKEYUP
        const usize before = [&] { std::lock_guard lock(mutex); return seen.size(); }();
        queue_.post_input(msg);
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard lock(mutex);
                if (seen.size() > before) return seen.back();
            }
            std::this_thread::sleep_for(1ms);
        }
        ADD_FAILURE() << "hook not called";
        return Fields{};
    };
    const auto expect = [](const Fields& f, u32 message, u32 vk, u32 scan, u32 flags) {
        EXPECT_EQ(f.message, message);
        EXPECT_EQ(f.vk, vk);
        EXPECT_EQ(f.scan, scan);
        EXPECT_EQ(f.flags, flags);
        EXPECT_EQ(f.time, 77u);
    };
    const Fields home = send(key(false), true, 0x1234, false, false);
    expect(home, 0x100, 0x24, 0x47, 0x11);
    EXPECT_EQ(home.extra, 0x1234u);
    expect(send(key(true), true, 0, false, false), 0x101, 0x24, 0x47, 0x91);
    // A device key is not flagged injected.
    expect(send(key(false), false, 0, false, false), 0x100, 0x24, 0x47, 0x01);
    expect(send(key(false, 0x10, 0x2A, false), true, 0, false, false), 0x100, 0xA0, 0x2A, 0x10);
    expect(send(key(false, 0x10, 0x36, false), true, 0, false, false), 0x100, 0xA1, 0x36, 0x11);
    expect(send(key(false, 0x11, 0x1D, false), true, 0, false, false), 0x100, 0xA2, 0x1D, 0x10);
    expect(send(key(false, 0x11, 0x1D, true), true, 0, false, false), 0x100, 0xA3, 0x1D, 0x11);
    expect(send(key(false, 0xA3, 0x1D, false), true, 0, false, false), 0x100, 0xA3, 0x1D, 0x10);
    expect(send(key(false, 0x12, 0x38, false), true, 0, true, true), 0x104, 0xA4, 0x38, 0x30);
    expect(send(key(true, 0x12, 0x38, false), true, 0, false, true), 0x101, 0xA4, 0x38, 0x90);
    expect(send(key(false, 0x12, 0x38, true), true, 0, true, true), 0x104, 0xA5, 0x38, 0x31);
}

// wheel: data=780000 flags=1 extra=77.
TEST_F(LowLevelHookTest, MouseStructureMatchesWindows) {
    std::atomic<bool> called{false};
    Fields f{};
    install(10, true, [&](u64 w, GuestAddr l) {
        f = {static_cast<u32>(w), memory_.read_u32(l + 8).value(), 0,
             memory_.read_u32(l + 12).value(), memory_.read_u32(l + 16).value(),
             memory_.read_u32(l + 24).value()};
        called = true;
        return 1u;
    }, kMouseLl);
    MSG wheel{};
    wheel.hwnd = window_;
    wheel.message = 0x020A;
    wheel.wParam = 120u << 16;
    wheel.time = 77;
    wheel.injected = true;
    wheel.extra_info = 0x77;
    queue_.post_input(wheel);
    for (int i = 0; i < 1000 && !called; ++i) std::this_thread::sleep_for(1ms);
    ASSERT_TRUE(called);
    EXPECT_EQ(f.message, 0x20Au);
    EXPECT_EQ(f.vk, 0x780000u);
    EXPECT_EQ(f.flags, 1u);
    EXPECT_EQ(f.time, 77u);
    EXPECT_EQ(f.extra, 0x77u);
}

// async=0 inside the hook for a key going down (Learn: the hook runs before
// the asynchronous key state is updated), in_send_message_ex=0.
TEST_F(LowLevelHookTest, HookSeesTheKeyStateBeforeTheEvent) {
    std::atomic<u64> state{99};
    std::atomic<u32> flags{99};
    install(10, true, [&](u64, GuestAddr) {
        flags = MessageQueue::current_send_flags();
        state = call(&User32ExtManager::impl_GetAsyncKeyState, kHome);
        return 0u;
    });
    bridge_.note_native_key_transition(kHome, true);
    queue_.post_input(key(false));
    ASSERT_GE(wait_for(WM::KEYDOWN), 0);
    EXPECT_EQ(state & 0x8000u, 0u);
    EXPECT_EQ(flags, 0u);
    bridge_.note_native_key_transition(kHome, false);
    queue_.post_input(key(true));
    ASSERT_GE(wait_for(WM::KEYUP), 0);
    EXPECT_EQ(state & 0x8000u, 0x8000u);
}

// owner_exit: unhook=0 gle=1404.
TEST_F(LowLevelHookTest, HookIsRemovedWhenItsThreadExits) {
    auto& t = install(10, true, [](u64, GuestAddr) { return 1u; });
    t.stop = true;
    t.thread.join();
    ext_->remove_hooks_for_thread(10);
    EXPECT_FALSE(ext_->low_level_hooks_installed(true));
    set_last_error(0);
    EXPECT_EQ(call(&User32ExtManager::impl_UnhookWindowsHookEx, t.handle), 0u);
    EXPECT_EQ(get_last_error(), 1404u);
    queue_.post_input(key(false));
    const i64 down = wait_for(WM::KEYDOWN);
    EXPECT_GE(down, 0);
    EXPECT_LT(down, 150);
}

} // namespace
