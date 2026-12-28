// SPDX-License-Identifier: LGPL-2.1-only
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>
#include "cocoa_bridge_test_fixture.hpp"
#include "ipc/macos_app_identity.hpp"
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <cstdlib>
#include <optional>
#include <string>

namespace {
void run_for(double seconds) {
    const auto until = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(static_cast<int>(seconds * 1000));
    while (std::chrono::steady_clock::now() < until) {
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]
            inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
    }
}
class ScopedEnv {
public:
    ScopedEnv(const char* name, const std::string& value) : m_name(name) {
        if (const char* previous = getenv(name)) m_previous = previous;
        setenv(name, value.c_str(), 1);
    }
    ~ScopedEnv() {
        if (m_previous) setenv(m_name, m_previous->c_str(), 1);
        else unsetenv(m_name);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;
private:
    const char* m_name;
    std::optional<std::string> m_previous;
};
// Counts -[NSApplication yieldActivationToApplication:] while it lives.
class YieldCounter {
public:
    YieldCounter() {
        s_count = 0;
        m_method = class_getInstanceMethod([NSApplication class],
                                           @selector(yieldActivationToApplication:));
        if (!m_method) return;
        s_original = method_getImplementation(m_method);
        method_setImplementation(m_method, reinterpret_cast<IMP>(&YieldCounter::yield));
    }
    ~YieldCounter() {
        if (m_method) method_setImplementation(m_method, s_original);
    }
    YieldCounter(const YieldCounter&) = delete;
    YieldCounter& operator=(const YieldCounter&) = delete;
    [[nodiscard]] int count() const { return s_count; }
private:
    static void yield(id self, SEL command, NSRunningApplication* app) {
        ++s_count;
        reinterpret_cast<void (*)(id, SEL, NSRunningApplication*)>(s_original)(self, command, app);
    }
    static inline int s_count = 0;
    static inline IMP s_original = nullptr;
    Method m_method = nullptr;
};
WindowData session_window(HWND hwnd, const wchar_t* title) {
    WindowData data;
    data.handle = hwnd;
    data.style = WS::OVERLAPPEDWINDOW;
    data.rect = {100, 100, 540, 380};
    data.client_rect = {0, 0, 440, 280};
    data.title = title;
    data.visible = true;
    return data;
}
}

TEST_F(CocoaBridgeTest, DockSessionTargetExcludesHiddenAndToolWindows) {
    auto data = session_window(0x801, L"Dock target");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    EXPECT_EQ(bridge.dock_session_target(), data.handle);
    auto tool = session_window(0x802, L"Tool");
    tool.ex_style = WS_EX::TOOLWINDOW;
    ASSERT_TRUE(bridge.create_window(tool.handle, tool).is_ok());
    bridge.set_visible(tool.handle, true);
    bridge.on_native_window_became_key(tool.handle);
    EXPECT_EQ(bridge.dock_session_target(), data.handle);
    bridge.set_visible(data.handle, false);
    EXPECT_EQ(bridge.dock_session_target(), NULL_HWND);
}

TEST_F(CocoaBridgeTest, DockSessionTrayReopenIsDeliveredOnce) {
    auto data = session_window(0x803, L"Tray target");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, false);
    unsigned delivered = 0;
    bridge.set_notify_icon_reopen_target([] { return std::optional<u64>(7); });
    bridge.set_notify_icon_input_handler([&](u64 key, NotifyIconInput input, i32, i32) {
        EXPECT_EQ(key, 7u);
        EXPECT_EQ(input, NotifyIconInput::Activate);
        ++delivered;
    });
    bridge.publish_dock_session();
    bridge.on_dock_reopen(false);
    EXPECT_EQ(delivered, 1u);
    EXPECT_FALSE(bridge.native_window_is_visible(data.handle));
}

// This helper runs in a freshly exec'd process: it exercises real AppKit
// activation policy and the distributed-notification transport, not a mock.
TEST_F(CocoaBridgeTest, DockSessionNativeWorker) {
    const char* endpoint = getenv("VITREO_DOCK_TEST_FD");
    if (!endpoint) GTEST_SKIP() << "subprocess helper";
    MessageQueue queue;
    bridge.set_message_queue(queue);
    // The AppUserModelID group this worker reports (default: the root's).
    if (const char* group = getenv("VITREO_DOCK_TEST_GROUP")) {
        const std::string value = group;
        bridge.set_app_user_model_id_resolver([value](HWND) { return value; });
    }
    const int fd = atoi(endpoint);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    auto data = session_window(0x810, L"Vitreo Dock regression child");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    run_for(2.2);
    const auto policy = [NSApp activationPolicy];
    const char ready = policy == NSApplicationActivationPolicyAccessory ? 'a'
        : policy == NSApplicationActivationPolicyRegular ? 'r' : 'x';
    ASSERT_EQ(write(fd, &ready, 1), 1);
    bool waiting_restore = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        char command = 0;
        if (read(fd, &command, 1) == 1) {
            if (command == 'q') break;
            if (command == 'm') {
                bridge.on_native_window_became_key(data.handle);
                for (NSWindow* window in [NSApp windows]) {
                    if ([window.title isEqualToString:@"Vitreo Dock regression child"])
                        [window miniaturize:nil];
                }
                waiting_restore = true;
                const char ack = 'm';
                write(fd, &ack, 1);
            }
            if (command == 'b') {
                // A window menu, then the activation a click gives the window.
                Win32MenuItem item; item.id = 77; item.text = L"Child item";
                Win32MenuItem popup; popup.is_popup = true; popup.text = L"Child menu";
                popup.children = {item};
                bridge.install_menu_bar(data.handle, Win32MenuBar{{popup}});
                for (NSWindow* window in [NSApp windows]) {
                    if ([window.title isEqualToString:@"Vitreo Dock regression child"])
                        [window makeKeyAndOrderFront:nil];
                }
                [NSApp activateIgnoringOtherApps:YES];
            }
            if (command == 'f') {
                const char front = [NSApp isActive] ? 'y' : 'n';
                write(fd, &front, 1);
            }
            if (command == 'p') {
                const char policy = [NSApp activationPolicy] == NSApplicationActivationPolicyRegular ? 'r' : 'a';
                write(fd, &policy, 1);
            }
        }
        run_for(0.03);
        MSG close_message{};
        if (queue.peek(close_message, data.handle, WM::CLOSE, WM::CLOSE, PM::REMOVE)) {
            const char closed = 'c';
            write(fd, &closed, 1);
        }
        if (queue.peek(close_message, data.handle, WM::COMMAND, WM::COMMAND, PM::REMOVE)) {
            const char chosen = close_message.wParam == 77 ? 'k' : '?';
            write(fd, &chosen, 1);
        }
        if (waiting_restore) {
            for (NSWindow* window in [NSApp windows]) {
                if ([window.title isEqualToString:@"Vitreo Dock regression child"] &&
                    !window.miniaturized && window.keyWindow && NSApp.active) {
                    waiting_restore = false;
                    const char restored = 'w';
                    write(fd, &restored, 1);
                }
            }
        }
    }
    close(fd);
}

TEST_F(CocoaBridgeTest, DockSessionNativeChildRestoreAndOwnerHandoff) {
    // The existing test environment deliberately makes every test an accessory.
    // This regression needs a real root plus separately exec'd accessory children.
    struct RootRole {
        std::string previous = getenv("VITREO_MACOS_PROCESS_ROLE")
            ? getenv("VITREO_MACOS_PROCESS_ROLE") : "";
        RootRole() { setenv("VITREO_MACOS_PROCESS_ROLE", "root", 1); }
        ~RootRole() {
            if (previous.empty()) unsetenv("VITREO_MACOS_PROCESS_ROLE");
            else setenv("VITREO_MACOS_PROCESS_ROLE", previous.c_str(), 1);
        }
    } role;

    auto root_window = session_window(0x820, L"Vitreo Dock regression owner");
    ASSERT_TRUE(bridge.create_window(root_window.handle, root_window).is_ok());
    bridge.set_visible(root_window.handle, false);
    char executable[4096];
    uint32_t length = sizeof(executable);
    ASSERT_EQ(_NSGetExecutablePath(executable, &length), 0);
    struct Worker { pid_t pid; int fd; };
    auto spawn_worker = [&](bool same_session) {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) return Worker{-1, -1};
        fcntl(sockets[0], F_SETFL, O_NONBLOCK);
        extern char** environ;
        std::vector<std::string> environment;
        for (char** e = environ; *e; ++e) {
            const std::string item(*e);
            if (!item.starts_with("VITREO_MACOS_PROCESS_ROLE=") &&
                !item.starts_with("VITREO_MACOS_APP_SESSION=") &&
                !item.starts_with("GTEST_TOTAL_SHARDS=") &&  // the child runs one named test
                !item.starts_with("GTEST_SHARD_") &&
                !item.starts_with("VITREO_DOCK_TEST_FD=")) environment.push_back(item);
        }
        uuid_t uuid; uuid_generate_random(uuid);
        char separate[37]; uuid_unparse_lower(uuid, separate);
        environment.push_back("VITREO_MACOS_PROCESS_ROLE=child");
        environment.push_back("VITREO_MACOS_APP_SESSION=" +
            (same_session ? ipc::macos_app_identity() : std::string(separate)));
        environment.push_back("VITREO_DOCK_TEST_FD=" + std::to_string(sockets[1]));
        std::vector<char*> env;
        for (auto& item : environment) env.push_back(item.data());
        env.push_back(nullptr);
        char filter[] = "--gtest_filter=CocoaBridgeTest.DockSessionNativeWorker";
        char* argv[] = {executable, filter, nullptr};
        pid_t child = 0;
        const int result = posix_spawn(&child, executable, nullptr, nullptr, argv, env.data());
        close(sockets[1]);
        return Worker{result == 0 ? child : -1, sockets[0]};
    };
    auto response = [&](Worker worker, double timeout) {
        char value = 0;
        const auto until = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<int>(timeout * 1000));
        while (std::chrono::steady_clock::now() < until) {
            if (read(worker.fd, &value, 1) == 1) return value;
            run_for(0.02);
        }
        return value;
    };
    auto finish = [](Worker worker) {
        write(worker.fd, "q", 1);
        close(worker.fd);
        int status = 0;
        EXPECT_EQ(waitpid(worker.pid, &status, 0), worker.pid);
        EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    Worker first = spawn_worker(true);
    ASSERT_GT(first.pid, 0);
    EXPECT_EQ(response(first, 5), 'a');
    Worker second = spawn_worker(true);
    ASSERT_GT(second.pid, 0);
    EXPECT_EQ(response(second, 5), 'a');
    Worker unrelated = spawn_worker(false);
    ASSERT_GT(unrelated.pid, 0);
    // A separate launch elects its own owner; it never joins this family.
    EXPECT_EQ(response(unrelated, 5), 'r');
    EXPECT_EQ([NSApp activationPolicy], NSApplicationActivationPolicyRegular);
    for (Worker worker : {first, second, unrelated}) {
        write(worker.fd, "m", 1);
        EXPECT_EQ(response(worker, 2), 'm');
        run_for(0.1);
    }
    [NSApp activateIgnoringOtherApps:YES];
    run_for(0.1);
    bridge.on_dock_reopen(false);
    EXPECT_EQ(response(second, 3), 'w');
    EXPECT_EQ(response(first, 0.2), 0);
    EXPECT_EQ(response(unrelated, 0.2), 0);
    // A crash has no leave notification: stale OS identity must be pruned.
    EXPECT_EQ(kill(second.pid, SIGKILL), 0);
    int crashed_status = 0;
    EXPECT_EQ(waitpid(second.pid, &crashed_status, 0), second.pid);
    EXPECT_TRUE(WIFSIGNALED(crashed_status));
    close(second.fd);
    run_for(1.2);
    [NSApp activateIgnoringOtherApps:YES];
    run_for(0.1);
    bridge.on_dock_reopen(false);
    EXPECT_EQ(response(first, 3), 'w');
    bridge.request_guest_quit();
    EXPECT_EQ(response(first, 2), 'c');
    EXPECT_EQ(response(unrelated, 0.2), 0);
    bridge.stop_dock_session();
    run_for(1.3);
    write(first.fd, "p", 1);
    EXPECT_EQ(response(first, 2), 'r');
    finish(first);
    finish(unrelated);
}

pid_t start_test(const char* name, int fd, const std::string& grant_entry) {
    char executable[4096];
    uint32_t length = sizeof(executable);
    if (_NSGetExecutablePath(executable, &length) != 0) return 0;
    ScopedEnv role("VITREO_MACOS_PROCESS_ROLE", "child");
    ScopedEnv grant(CocoaBridge::kForegroundGrantEnv, grant_entry.substr(grant_entry.find('=') + 1));
    ScopedEnv endpoint("VITREO_DOCK_TEST_FD", std::to_string(fd));
    ScopedEnv shards("GTEST_TOTAL_SHARDS", "1");
    ScopedEnv shard("GTEST_SHARD_INDEX", "0");
    std::string filter = std::string("--gtest_filter=CocoaBridgeTest.") + name;
    char* argv[] = {executable, filter.data(), nullptr};
    extern char** environ;
    pid_t child = 0;
    return posix_spawn(&child, executable, nullptr, nullptr, argv, environ) == 0 ? child : 0;
}

// A process with the start grant that creates a hidden window first and shows
// a window when it is told to.
TEST_F(CocoaBridgeTest, ForegroundGrantWorker) {
    const char* endpoint = getenv("VITREO_DOCK_TEST_FD");
    if (!endpoint) GTEST_SKIP() << "subprocess helper";
    MessageQueue queue;
    bridge.set_message_queue(queue);
    const int fd = atoi(endpoint);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    // AppKit lists the process from here on; the launch itself follows later,
    // as it does in a program that takes a moment to create its window. The
    // main thread waits in its run loop meanwhile, as a guest's does.
    [NSApplication sharedApplication];
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.3, false);
    auto data = session_window(0x830, L"Vitreo foreground grant child");
    data.visible = false;
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    auto quiet = session_window(0x832, L"Vitreo shown without activation");
    quiet.visible = false;
    ASSERT_TRUE(bridge.create_window(quiet.handle, quiet).is_ok());
    run_for(0.6);
    const pid_t self = getpid();
    ASSERT_EQ(write(fd, &self, sizeof(self)), static_cast<ssize_t>(sizeof(self)));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (std::chrono::steady_clock::now() < deadline) {
        char command = 0;
        if (read(fd, &command, 1) == 1) {
            if (command == 'q') break;
            if (command == 's') bridge.set_visible(data.handle, true);
            if (command == 'n') bridge.show_without_activation(quiet.handle);
        }
        bridge.pump_events(queue);
        run_for(0.02);
    }
}

// Starts that process and is gone long before it shows a window.
TEST_F(CocoaBridgeTest, ForegroundGrantRelay) {
    const char* endpoint = getenv("VITREO_DOCK_TEST_FD");
    if (!endpoint) GTEST_SKIP() << "subprocess helper";
    EXPECT_GT(start_test("ForegroundGrantWorker", atoi(endpoint),
                         bridge.foreground_grant_env_entry()), 0);
}

// The same, but it has the foreground with a window of its own until then.
TEST_F(CocoaBridgeTest, ForegroundGrantClosingLauncher) {
    const char* endpoint = getenv("VITREO_DOCK_TEST_FD");
    if (!endpoint) GTEST_SKIP() << "subprocess helper";
    MessageQueue queue;
    bridge.set_message_queue(queue);
    auto data = session_window(0x833, L"Vitreo launcher that closes");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    for (int i = 0; i < 250 && ![NSApp isActive]; ++i) {
        bridge.pump_events(queue);
        run_for(0.02);
    }
    EXPECT_TRUE([NSApp isActive]) << "a launched program takes the foreground with its window";
    EXPECT_GT(start_test("ForegroundGrantWorker", atoi(endpoint),
                         bridge.foreground_grant_env_entry()), 0);
}

// Learn SetForegroundWindow: a process "started by the foreground process" may
// set the foreground. Creating a hidden window does not set it, so the launcher
// keeps the foreground until the child shows a window that activates.
// @p has_window: @p start shows a window itself before it is gone. The
// foreground then comes back to the launcher first.
void expect_foreground_only_with_a_shown_window(CocoaBridge& bridge, const char* start,
                                                bool has_window = false) {
    ScopedEnv role("VITREO_MACOS_PROCESS_ROLE", "root");
    auto root_window = session_window(0x831, L"Vitreo foreground grant launcher");
    ASSERT_TRUE(bridge.create_window(root_window.handle, root_window).is_ok());
    bridge.set_visible(root_window.handle, true);
    [NSApp activateIgnoringOtherApps:YES];
    run_for(0.5);
    if (![NSApp isActive]) GTEST_SKIP() << "the session does not activate this test";

    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
    fcntl(sockets[0], F_SETFL, O_NONBLOCK);
    // AppKit makes every process ask for activation when it launches. macOS
    // grants that to a process this one yielded to.
    const YieldCounter yields;
    const pid_t started = start_test(start, sockets[1], bridge.foreground_grant_env_entry());
    close(sockets[1]);
    ASSERT_GT(started, 0);
    pid_t child = 0;
    bool kept = true;
    for (int i = 0; i < 400 && child == 0; ++i) {
        run_for(0.02);
        kept = kept && [NSApp isActive] == YES;
        (void)read(sockets[0], &child, sizeof(child));
    }
    ASSERT_GT(child, 0);
    if (has_window) {
        // macOS brings back the application that started it when that one has
        // a bundle, as a running guest does. A test program has none.
        run_for(0.3);
        [NSApp activateIgnoringOtherApps:YES];
        for (int i = 0; i < 100 && ![NSApp isActive]; ++i) run_for(0.02);
        ASSERT_TRUE([NSApp isActive]) << "the foreground came back";
    } else {
        EXPECT_TRUE(kept) << "a hidden window took the foreground";
        EXPECT_EQ(yields.count(), 0) << "a hidden window was offered the foreground";
    }
    const auto offered = yields.count();
    ASSERT_EQ(write(sockets[0], "n", 1), 1);
    run_for(0.6);
    EXPECT_EQ(yields.count(), offered) << "SW_SHOWNOACTIVATE asked for the foreground";
    EXPECT_TRUE([NSApp isActive]);

    ASSERT_EQ(write(sockets[0], "s", 1), 1);
    pid_t front = 0;
    for (int i = 0; i < 150 && front != child; ++i) {
        run_for(0.02);
        front = [[[NSWorkspace sharedWorkspace] frontmostApplication] processIdentifier];
    }
    EXPECT_EQ(front, child) << "the window the child shows takes the foreground";
    write(sockets[0], "q", 1);
    char end = 0;
    for (int i = 0; i < 300 && read(sockets[0], &end, 1) != 0; ++i) run_for(0.02);
    close(sockets[0]);
    int status = 0;
    EXPECT_EQ(waitpid(started, &status, 0), started);
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

TEST_F(CocoaBridgeTest, AChildTakesTheForegroundOnlyWithAWindowItShows) {
    expect_foreground_only_with_a_shown_window(bridge, "ForegroundGrantWorker");
}

TEST_F(CocoaBridgeTest, AChildOfALauncherThatIsGoneTakesTheForegroundAsWell) {
    expect_foreground_only_with_a_shown_window(bridge, "ForegroundGrantRelay");
}

TEST_F(CocoaBridgeTest, AChildOfALauncherThatClosedItsWindowTakesTheForegroundAsWell) {
    expect_foreground_only_with_a_shown_window(bridge, "ForegroundGrantClosingLauncher",
                                               /*has_window=*/true);
}

// The start grant travels down CreateProcess. A process puts its own behind the
// one it came with, and one without any gives none. It answers only to its own
// part: the launcher's other children show the launcher's.
TEST_F(CocoaBridgeTest, AStartGrantIsPassedOnWithOnesOwn) {
    const std::string name = std::string(CocoaBridge::kForegroundGrantEnv) + "=";
    const std::string own = std::to_string(getpid()) + ".0";
    {
        ScopedEnv given(CocoaBridge::kForegroundGrantEnv, "4711.2");
        CocoaBridge process;
        EXPECT_TRUE(process.process_may_set_foreground());
        EXPECT_EQ(process.foreground_grant_env_entry(), name + "4711.2/" + own);
        EXPECT_FALSE(process.yield_foreground(getpid(), "4711.2")) << "a sibling";
        EXPECT_FALSE(process.yield_foreground(getpid(), "4711.2/4712.0")) << "its child";
        EXPECT_FALSE(process.yield_foreground(getpid(), "1" + own)) << "not a whole part";
    }
    {
        std::string longest = "1.0";
        for (int i = 2; i < 200; ++i) longest += "/" + std::to_string(i) + ".0";
        ScopedEnv given(CocoaBridge::kForegroundGrantEnv, longest.c_str());
        CocoaBridge process;
        const std::string entry = process.foreground_grant_env_entry();
        EXPECT_LT(entry.size(), 600u) << "the oldest parts go";
        EXPECT_TRUE(entry.ends_with("/199.0/" + own));
    }
    ScopedEnv none(CocoaBridge::kForegroundGrantEnv, "0");
    CocoaBridge process;
    EXPECT_EQ(process.foreground_grant_env_entry(), name + ([NSApp isActive] ? own : "0"));
    EXPECT_FALSE(process.yield_foreground(getpid(), "4711.2")) << "somebody else's grant";
}

// The taskbar groups by AppUserModelID, not by process tree (Learn
// "Application User Model IDs"): a child with the root's ID stays under the
// root's Dock tile, a child with another ID -- a game a launcher started --
// gets its own, and the root's Dock Quit closes only its own group.
TEST_F(CocoaBridgeTest, DockSessionChildWithAnotherAppUserModelIdOwnsItsTile) {
    struct RootRole {
        std::string previous = getenv("VITREO_MACOS_PROCESS_ROLE")
            ? getenv("VITREO_MACOS_PROCESS_ROLE") : "";
        RootRole() { setenv("VITREO_MACOS_PROCESS_ROLE", "root", 1); }
        ~RootRole() {
            if (previous.empty()) unsetenv("VITREO_MACOS_PROCESS_ROLE");
            else setenv("VITREO_MACOS_PROCESS_ROLE", previous.c_str(), 1);
        }
    } role;
    auto root_window = session_window(0x840, L"Vitreo Dock group owner");
    ASSERT_TRUE(bridge.create_window(root_window.handle, root_window).is_ok());
    bridge.set_visible(root_window.handle, false);
    char executable[4096];
    uint32_t length = sizeof(executable);
    ASSERT_EQ(_NSGetExecutablePath(executable, &length), 0);
    struct Worker { pid_t pid; int fd; };
    auto spawn_worker = [&](const char* group) {
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) return Worker{-1, -1};
        fcntl(sockets[0], F_SETFL, O_NONBLOCK);
        extern char** environ;
        std::vector<std::string> environment;
        for (char** e = environ; *e; ++e) {
            const std::string item(*e);
            if (!item.starts_with("VITREO_MACOS_PROCESS_ROLE=") &&
                !item.starts_with("VITREO_MACOS_APP_SESSION=") &&
                !item.starts_with("VITREO_DOCK_TEST_GROUP=") &&
                !item.starts_with("GTEST_TOTAL_SHARDS=") &&  // the child runs one named test
                !item.starts_with("GTEST_SHARD_") &&
                !item.starts_with("VITREO_DOCK_TEST_FD=")) environment.push_back(item);
        }
        environment.push_back("VITREO_MACOS_PROCESS_ROLE=child");
        environment.push_back("VITREO_MACOS_APP_SESSION=" + ipc::macos_app_identity());
        if (group) environment.push_back(std::string("VITREO_DOCK_TEST_GROUP=") + group);
        environment.push_back("VITREO_DOCK_TEST_FD=" + std::to_string(sockets[1]));
        std::vector<char*> env;
        for (auto& item : environment) env.push_back(item.data());
        env.push_back(nullptr);
        char filter[] = "--gtest_filter=CocoaBridgeTest.DockSessionNativeWorker";
        char* argv[] = {executable, filter, nullptr};
        pid_t child = 0;
        const int result = posix_spawn(&child, executable, nullptr, nullptr, argv, env.data());
        close(sockets[1]);
        return Worker{result == 0 ? child : -1, sockets[0]};
    };
    auto response = [&](Worker worker, double timeout) {
        char value = 0;
        const auto until = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<int>(timeout * 1000));
        while (std::chrono::steady_clock::now() < until) {
            if (read(worker.fd, &value, 1) == 1) return value;
            run_for(0.02);
        }
        return value;
    };
    auto finish = [](Worker worker) {
        write(worker.fd, "q", 1);
        close(worker.fd);
        int status = 0;
        EXPECT_EQ(waitpid(worker.pid, &status, 0), worker.pid);
        EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    };
    Worker helper = spawn_worker(nullptr);
    ASSERT_GT(helper.pid, 0);
    EXPECT_EQ(response(helper, 5), 'a');
    Worker game = spawn_worker("image:C:\\GAMES\\GAME.EXE");
    ASSERT_GT(game.pid, 0);
    EXPECT_EQ(response(game, 5), 'r');
    EXPECT_EQ([NSApp activationPolicy], NSApplicationActivationPolicyRegular);
    bridge.request_guest_quit();
    EXPECT_EQ(response(helper, 2), 'c');
    EXPECT_EQ(response(game, 0.5), 0);
    write(game.fd, "p", 1);
    EXPECT_EQ(response(game, 2), 'r');
    finish(helper);
    finish(game);
}

TEST_F(CocoaBridgeTest, DockSessionWorkerShutdownDetachesBeforeNativeCleanup) {
    auto data = session_window(0x830, L"Dock shutdown regression");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    std::thread worker([&] { bridge.begin_shutdown(); });
    worker.join();
    EXPECT_FALSE(bridge.route_dock_session());
    run_for(0.1);
    EXPECT_EQ([NSApp activationPolicy], NSApplicationActivationPolicyAccessory);
}

// AppKit can refuse a minimize (notably around Space transitions). A later
// activation of the still-visible, already-key window must restore the
// guest's requested minimize state before its activation notification.
TEST_F(CocoaBridgeTest, AppActivationRestoresARefusedMinimizeBeforeActivation) {
    MessageQueue queue;
    bridge.set_message_queue(queue);
    auto data = session_window(0x8f1, L"Vitreo refused minimize regression");
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    NSWindow* window = nil;
    for (NSWindow* candidate in [NSApp windows]) {
        if ([[candidate title] isEqualToString:@"Vitreo refused minimize regression"]) window = candidate;
    }
    ASSERT_NE(window, nil);
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
    run_for(0.1);
    ASSERT_TRUE([NSApp isActive]);
    ASSERT_TRUE([window isKeyWindow]);

    Class original = object_getClass(window);
    Class refuses = objc_getClass("VtrRefusedMinimizeRegression");
    if (refuses == Nil) {
        refuses = objc_allocateClassPair(original, "VtrRefusedMinimizeRegression", 0);
        ASSERT_NE(refuses, Nil);
        const auto method = class_getInstanceMethod(original, @selector(miniaturize:));
        ASSERT_TRUE(class_addMethod(refuses, @selector(miniaturize:),
            reinterpret_cast<IMP>(+[](id, SEL, id) {}), method_getTypeEncoding(method)));
        objc_registerClassPair(refuses);
    }
    struct RestoreClass {
        NSWindow* window; Class original;
        ~RestoreClass() { object_setClass(window, original); }
    } restore{window, original};
    object_setClass(window, refuses);
    std::vector<std::string> events;
    struct ClearCallbacks {
        CocoaBridge& bridge;
        ~ClearCallbacks() {
            bridge.set_native_show_state_callback({});
            bridge.set_native_application_activation_callback({});
        }
    } clear_callbacks{bridge};
    bridge.set_native_show_state_callback([&](HWND hwnd, bool minimized, bool) {
        if (hwnd == data.handle && !minimized) events.emplace_back("restore");
    });
    bridge.set_native_application_activation_callback([&](HWND hwnd, bool active, u32) -> u32 {
        if (hwnd == data.handle && active) events.emplace_back("activate");
        return 1u; // WM_MOUSEACTIVATE: MA_ACTIVATE
    });
    bridge.set_minimized(data.handle, true);
    ASSERT_FALSE([window isMiniaturized]);
    ASSERT_TRUE([window isVisible]);
    ASSERT_TRUE([window isKeyWindow]);
    events.clear();
    bridge.on_app_did_become_active(); // no fresh became-key notification
    EXPECT_EQ(events, (std::vector<std::string>{"restore"}));
    // Model the normal ShowWindow(SW_RESTORE) acknowledgement. Until then,
    // activation must not capture the guest's still-minimized state.
    bridge.set_minimized(data.handle, false);
    events.clear();
    bridge.on_app_did_become_active();
    EXPECT_EQ(events, (std::vector<std::string>{"activate"}));

    // A native restore observation also queues owner-thread work. It must
    // not acknowledge the guest's requested minimize before ShowWindow does.
    bridge.set_minimized(data.handle, true);
    events.clear();
    bridge.on_native_show_state(data.handle, false, false);
    EXPECT_EQ(events, (std::vector<std::string>{"restore"}));
    events.clear();
    bridge.on_app_did_become_active();
    EXPECT_EQ(events, (std::vector<std::string>{"restore"}));
    bridge.set_minimized(data.handle, false);
    events.clear();
    bridge.on_app_did_become_active();
    EXPECT_EQ(events, (std::vector<std::string>{"activate"}));
}

// A game that makes a new window for each display mode destroys the old one
// while its Space still forms. AppKit puts a window closed then back on screen
// when the transition ends, and ignores another window's toggle until then:
// the old window closes at the end, and the new one enters its Space after it.
TEST_F(CocoaBridgeTest, WindowDestroyedDuringSpaceTransitionClosesAtItsEnd) {
    static int toggles;
    toggles = 0;
    const auto make = [&](HWND hwnd, const wchar_t* title) -> NSWindow* {
        auto data = session_window(hwnd, title);
        data.style = WS::POPUP;
        if (!bridge.create_window(hwnd, data).is_ok()) return nil;
        bridge.set_visible(hwnd, true);
        NSString* wanted = [[[NSString alloc] initWithBytes:title length:wcslen(title) * sizeof(wchar_t)
                                                   encoding:NSUTF32LittleEndianStringEncoding] autorelease];
        for (NSWindow* window in [NSApp windows])
            if ([window.title isEqualToString:wanted]) return window;
        return nil;
    };
    NSWindow* old_window = make(0x8f4, L"Vitreo old mode window");
    NSWindow* new_window = make(0x8f5, L"Vitreo new mode window");
    ASSERT_NE(old_window, nil);
    ASSERT_NE(new_window, nil);
    // Only an active app forms a Space; macOS does not give a test program the
    // focus while the user works elsewhere.
    struct ActiveApp {
        Method method = class_getInstanceMethod([NSApplication class], @selector(isActive));
        IMP original = method_setImplementation(method, reinterpret_cast<IMP>(+[](id, SEL) -> BOOL { return YES; }));
        ~ActiveApp() { method_setImplementation(method, original); }
    } active_app;

    // The new window counts its toggles instead of taking the screen.
    Class original = object_getClass(new_window);
    Class counts = objc_getClass("VtrCountedSpaceToggle");
    if (counts == Nil) {
        counts = objc_allocateClassPair(original, "VtrCountedSpaceToggle", 0);
        ASSERT_NE(counts, Nil);
        const auto method = class_getInstanceMethod(original, @selector(toggleFullScreen:));
        ASSERT_TRUE(class_addMethod(counts, @selector(toggleFullScreen:),
            reinterpret_cast<IMP>(+[](id, SEL, id) { ++toggles; }), method_getTypeEncoding(method)));
        objc_registerClassPair(counts);
    }
    struct RestoreClass {
        NSWindow* window; Class original;
        ~RestoreClass() { object_setClass(window, original); }
    } restore{new_window, original};
    object_setClass(new_window, counts);

    bridge.on_native_space_transition_began(0x8f4);
    bridge.set_window_fullscreen(0x8f5, true);
    EXPECT_EQ(toggles, 0) << "the old window's transition still runs";
    bridge.destroy_window(0x8f4);
    run_for(0.05);
    EXPECT_EQ(toggles, 0);
    EXPECT_EQ([old_window alphaValue], 0.0) << "a destroyed window shows nothing";

    // The end of the transition, as AppKit reports it: the window is back.
    [old_window orderFront:nil];
    [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidEnterFullScreenNotification
                                                        object:old_window];
    run_for(0.05);
    EXPECT_FALSE([old_window isVisible]);
    EXPECT_EQ(toggles, 1) << "the waiting window enters its Space now";
    bridge.set_window_fullscreen(0x8f5, false);
}

namespace {
NSWindow* window_titled(const wchar_t* title) {
    NSString* wanted = [[[NSString alloc] initWithBytes:title length:wcslen(title) * sizeof(wchar_t)
                                               encoding:NSUTF32LittleEndianStringEncoding] autorelease];
    for (NSWindow* window in [NSApp windows])
        if ([window.title isEqualToString:wanted]) return window;
    return nil;
}
// The client area of @p window in Windows screen coordinates.
windowing::Rect native_client(NSWindow* window) {
    const NSRect content = [window contentRectForFrameRect:window.frame];
    const i32 left = static_cast<i32>(content.origin.x);
    const i32 top = static_cast<i32>(NSMaxY([NSScreen screens][0].frame) - NSMaxY(content));
    return {left, top, left + static_cast<i32>(content.size.width),
            top + static_cast<i32>(content.size.height)};
}
bool same(const windowing::Rect& a, const windowing::Rect& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}
}

// AppKit keeps windows below the menu bar. A captionless one at the corner of
// the screen, or across its whole width, is laid out against the screen: it
// stays there, and the guest is not told that it moved.
TEST_F(CocoaBridgeTest, CaptionlessWindowStaysAtTheCornerOfTheScreen) {
    auto data = session_window(0x8f6, L"Vitreo captionless window");
    data.style = WS::POPUP;
    data.rect = {0, 0, 640, 480};
    data.client_rect = {0, 0, 640, 480};
    int moves = 0;
    bridge.set_native_move_callback([&](HWND, i32, i32) { ++moves; });
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    run_for(0.05);
    NSWindow* window = window_titled(L"Vitreo captionless window");
    ASSERT_NE(window, nil);
    EXPECT_TRUE(same(native_client(window), {0, 0, 640, 480}))
        << NSStringFromRect(window.frame).UTF8String;
    const auto monitor = bridge.get_primary_monitor_info();
    const windowing::Rect wide{monitor.left - 60, -15, monitor.right + 60, 500};
    bridge.set_frame(data.handle, wide);
    run_for(0.05);
    EXPECT_TRUE(same(native_client(window), wide)) << NSStringFromRect(window.frame).UTF8String;
    EXPECT_EQ(moves, 0);
}

// Learn SetWindowLong: a changed frame style shows after SetWindowPos with
// SWP_FRAMECHANGED. The host window gains and loses its title bar with it.
TEST_F(CocoaBridgeTest, FrameStyleChangedLaterReachesTheHostWindow) {
    auto data = session_window(0x8f7, L"Vitreo style window");
    data.style = WS::POPUP;
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    NSWindow* window = window_titled(L"Vitreo style window");
    ASSERT_NE(window, nil);
    ASSERT_EQ(window.styleMask & NSWindowStyleMaskTitled, 0u);

    const windowing::Rect client{200, 160, 640, 440};
    bridge.set_frame_style(data.handle, WS::OVERLAPPEDWINDOW | WS::VISIBLE);
    bridge.set_frame(data.handle, client);
    EXPECT_NE(window.styleMask & NSWindowStyleMaskTitled, 0u);
    EXPECT_NE(window.styleMask & NSWindowStyleMaskResizable, 0u);
    EXPECT_TRUE(same(native_client(window), client)) << NSStringFromRect(window.frame).UTF8String;

    bridge.set_frame_style(data.handle, WS::POPUP | WS::VISIBLE);
    bridge.set_frame(data.handle, client);
    EXPECT_EQ(window.styleMask & NSWindowStyleMaskTitled, 0u);
    EXPECT_TRUE(same(native_client(window), client)) << NSStringFromRect(window.frame).UTF8String;
}

namespace {
// A window whose Space is only asked for: a test does not take the screen.
struct NoSpace {
    NSWindow* window;
    Class original;
    explicit NoSpace(NSWindow* w) : window(w), original(object_getClass(w)) {
        Class quiet = objc_getClass("VtrNoSpaceToggle");
        if (quiet == Nil) {
            quiet = objc_allocateClassPair(original, "VtrNoSpaceToggle", 0);
            class_addMethod(quiet, @selector(toggleFullScreen:),
                            reinterpret_cast<IMP>(+[](id, SEL, id) {}), "v@:@");
            objc_registerClassPair(quiet);
        }
        object_setClass(window, quiet);
    }
    ~NoSpace() { object_setClass(window, original); }
};
}

// While a window is in its Space AppKit animates, sizes and places it. The
// guest did none of it and neither did the user: it hears of nothing, and gets
// its own rectangle and the style it has by then back at the end.
TEST_F(CocoaBridgeTest, SpaceGivesTheGuestsRectangleAndStyleBack) {
    auto data = session_window(0x8f8, L"Vitreo mode window");
    data.style = WS::POPUP;
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    bridge.set_visible(data.handle, true);
    NSWindow* window = window_titled(L"Vitreo mode window");
    ASSERT_NE(window, nil);
    std::vector<std::string> told;
    bridge.set_native_move_callback([&](HWND, i32, i32) { told.push_back("move"); });
    bridge.set_native_move_size_callback([&](HWND, bool) { told.push_back("movesize"); });
    bridge.set_native_resize_callback([&](HWND, i32, i32) {
        told.push_back("size");
        return true;
    });
    NSNotificationCenter* center = [NSNotificationCenter defaultCenter];

    const NoSpace no_space(window);
    bridge.set_window_fullscreen(data.handle, true);
    [center postNotificationName:NSWindowWillStartLiveResizeNotification object:window];
    EXPECT_TRUE(bridge.on_native_resize(data.handle, 1800, 1130));
    [center postNotificationName:NSWindowDidEndLiveResizeNotification object:window];
    EXPECT_TRUE(told.empty()) << told.front();

    // The guest leaves the mode as a window with a title bar.
    const windowing::Rect client{220, 180, 860, 660};
    bridge.on_native_space_transition_began(data.handle);
    bridge.set_window_fullscreen(data.handle, false);
    bridge.set_frame_style(data.handle, WS::OVERLAPPEDWINDOW | WS::VISIBLE);
    bridge.set_frame(data.handle, client);
    EXPECT_EQ(window.styleMask & NSWindowStyleMaskTitled, 0u) << "the mask is AppKit's for now";
    [center postNotificationName:NSWindowWillStartLiveResizeNotification object:window];
    [center postNotificationName:NSWindowDidEndLiveResizeNotification object:window];
    [center postNotificationName:NSWindowDidExitFullScreenNotification object:window];
    run_for(0.05);
    EXPECT_TRUE(told.empty()) << told.front();
    EXPECT_NE(window.styleMask & NSWindowStyleMaskTitled, 0u);
    EXPECT_TRUE(same(native_client(window), client)) << NSStringFromRect(window.frame).UTF8String;
}

// The origin that turns client points into screen points: the guest's own
// rectangle, except for a window that is the guest's screen (exclusive).
TEST_F(CocoaBridgeTest, ClientOriginFollowsTheGuestRectangleInASpace) {
    auto data = session_window(0x8f9, L"Vitreo origin window");
    data.style = WS::POPUP;
    data.rect = {60, 44, 700, 524};
    data.client_rect = {0, 0, 640, 480};
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    const auto origin = [&] {
        const windowing::Point point = bridge.guest_client_origin(data.handle);
        return std::pair<i32, i32>{point.x, point.y};
    };
    using Origin = std::pair<i32, i32>;
    EXPECT_EQ(origin(), (Origin{60, 44}));
    const NoSpace no_space(window_titled(L"Vitreo origin window"));
    bridge.set_window_fullscreen(data.handle, true);
    EXPECT_EQ(origin(), (Origin{0, 0})) << "an exclusive owner's window is the screen";
    bridge.set_guest_screen(data.handle, false);
    EXPECT_EQ(origin(), (Origin{60, 44})) << "still in its Space, its mode given back";
    bridge.set_window_fullscreen(data.handle, true);
    EXPECT_EQ(origin(), (Origin{0, 0})) << "taken again";
    bridge.set_window_fullscreen(data.handle, false);
    EXPECT_EQ(origin(), (Origin{60, 44}));
}

// A game that builds its full-screen window again when it loses the foreground
// builds it behind the application the user went to, which stays active.
TEST_F(CocoaBridgeTest, CoveringWindowShownWithoutTheForegroundStaysBehind) {
    NSWindow* front = [[[NSWindow alloc] initWithContentRect:NSMakeRect(200, 200, 200, 150)
        styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO] autorelease];
    front.releasedWhenClosed = NO;
    [front orderFrontRegardless];
    run_for(0.2);  // What earlier tests asked of the application has happened.
    const auto place = [](NSWindow* window) {
        return [[NSWindow windowNumbersWithOptions:0] indexOfObject:@(window.windowNumber)];
    };
    bridge.on_app_did_resign_active();

    const auto monitor = bridge.get_primary_monitor_info();
    auto data = session_window(0x8fa, L"Vitreo game left behind");
    data.style = WS::POPUP;
    data.rect = {monitor.left - 60, monitor.top + 40, monitor.right + 60, monitor.bottom - 40};
    data.client_rect = {0, 0, data.rect.width(), data.rect.height()};
    ASSERT_TRUE(bridge.create_window(data.handle, data).is_ok());
    NSWindow* game = window_titled(L"Vitreo game left behind");
    ASSERT_NE(game, nil);
    const NoSpace no_space(game);
    bridge.set_visible(data.handle, true);
    run_for(0.05);
    EXPECT_TRUE([game isVisible]);
    ASSERT_NE(place(front), static_cast<NSUInteger>(NSNotFound));
    ASSERT_NE(place(game), static_cast<NSUInteger>(NSNotFound));
    EXPECT_GT(place(game), place(front));
    EXPECT_FALSE([game isKeyWindow]);
    EXPECT_EQ(bridge.active_hwnd(), NULL_HWND);

    // An ordinary window of such a process is shown as before.
    auto tool = session_window(0x8fb, L"Vitreo window of its own");
    ASSERT_TRUE(bridge.create_window(tool.handle, tool).is_ok());
    bridge.set_visible(tool.handle, true);
    run_for(0.05);
    NSWindow* window = window_titled(L"Vitreo window of its own");
    ASSERT_NE(window, nil);
    EXPECT_LT(place(window), place(game));
    [front orderOut:nil];
}

namespace {
NSMenuItem* top_menu(NSString* title) { return [[NSApp mainMenu] itemWithTitle:title]; }
Win32MenuBar one_menu(const wchar_t* title, u16 id) {
    Win32MenuItem item; item.id = id; item.text = L"Item";
    Win32MenuItem popup; popup.is_popup = true; popup.text = title; popup.children = {item};
    return Win32MenuBar{{popup}};
}
}

// Win32 gives each window its own menu; the macOS menu bar has to follow the
// active one.
TEST_F(CocoaBridgeTest, MenuBarFollowsTheActiveWindow) {
    MessageQueue queue;
    bridge.set_message_queue(queue);
    auto a = session_window(0x901, L"Menu A"), b = session_window(0x902, L"Menu B");
    auto plain = session_window(0x903, L"No menu"), dialog = session_window(0x904, L"Dialog of A");
    dialog.owner = a.handle;
    for (auto* window : {&a, &b, &plain, &dialog})
        ASSERT_TRUE(bridge.create_window(window->handle, *window).is_ok());
    const auto activate = [&](HWND hwnd) {
        NSString* title = hwnd == a.handle ? @"Menu A" : hwnd == b.handle ? @"Menu B"
            : hwnd == plain.handle ? @"No menu" : @"Dialog of A";
        for (NSWindow* window in [NSApp windows])
            if ([window.title isEqualToString:title]) [window makeKeyAndOrderFront:nil];
        bridge.on_native_window_became_key(hwnd);
    };
    activate(a.handle);
    bridge.install_menu_bar(a.handle, one_menu(L"Alpha", 1));
    bridge.install_menu_bar(b.handle, one_menu(L"Beta", 2));
    EXPECT_NE(top_menu(@"Alpha"), nil) << "a background window's menu does not take the bar";
    EXPECT_EQ(top_menu(@"Beta"), nil);
    for (int round = 0; round < 3; ++round) {
        activate(b.handle);
        EXPECT_NE(top_menu(@"Beta"), nil);
        EXPECT_EQ(top_menu(@"Alpha"), nil);
        activate(a.handle);
        EXPECT_NE(top_menu(@"Alpha"), nil);
        EXPECT_EQ(top_menu(@"Beta"), nil);
    }
    // State set while the window is in the background is there on return,
    // and does not touch the same command in the bar on screen.
    bridge.install_menu_bar(b.handle, one_menu(L"Beta", 1));
    bridge.check_menu_item(b.handle, 1, true);
    bridge.enable_menu_item(b.handle, 1, false);
    EXPECT_EQ([[top_menu(@"Alpha").submenu itemAtIndex:0] state], NSControlStateValueOff);
    activate(b.handle);
    EXPECT_EQ([[top_menu(@"Beta").submenu itemAtIndex:0] state], NSControlStateValueOn);
    EXPECT_FALSE([[top_menu(@"Beta").submenu itemAtIndex:0] isEnabled]);
    bridge.check_menu_item(b.handle, 1, false);
    EXPECT_EQ([[top_menu(@"Beta").submenu itemAtIndex:0] state], NSControlStateValueOff);
    // An owned dialog shows its owner's menu; an unrelated window without a
    // menu leaves the visible one usable, as on Windows.
    activate(dialog.handle);
    EXPECT_NE(top_menu(@"Alpha"), nil);
    activate(plain.handle);
    EXPECT_NE(top_menu(@"Alpha"), nil);
    // SetMenu(NULL), and a destroyed window, take the menu away.
    activate(a.handle);
    bridge.install_menu_bar(a.handle, Win32MenuBar{});
    EXPECT_EQ(top_menu(@"Alpha"), nil);
    activate(b.handle);
    EXPECT_NE(top_menu(@"Beta"), nil);
    bridge.destroy_window(b.handle);
    EXPECT_EQ(top_menu(@"Beta"), nil);
    EXPECT_NE(top_menu(@"Edit"), nil);
}

// macOS gives an accessory application no menu bar: clicking a helper
// process's window leaves the previous application's menus up. The Dock
// tile's owner shows the helper's menu, and the helper stays active.
TEST_F(CocoaBridgeTest, DockSessionOwnerShowsAnAccessoryPeersMenuBar) {
    struct RootRole {
        std::string previous = getenv("VITREO_MACOS_PROCESS_ROLE")
            ? getenv("VITREO_MACOS_PROCESS_ROLE") : "";
        RootRole() { setenv("VITREO_MACOS_PROCESS_ROLE", "root", 1); }
        ~RootRole() {
            if (previous.empty()) unsetenv("VITREO_MACOS_PROCESS_ROLE");
            else setenv("VITREO_MACOS_PROCESS_ROLE", previous.c_str(), 1);
        }
    } role;
    auto root_window = session_window(0x920, L"Vitreo menu owner");
    ASSERT_TRUE(bridge.create_window(root_window.handle, root_window).is_ok());
    bridge.set_visible(root_window.handle, false);
    // A notification-area icon's AppKit window counts as visible and as not
    // on the active Space; it must not stop the owner from helping.
    NSStatusItem* tray = [[NSStatusBar systemStatusBar] statusItemWithLength:24];
    tray.button.title = @"V";
    run_for(0.3);
    std::vector<std::pair<HWND, bool>> guest_activations;
    bridge.set_native_application_activation_callback([&](HWND hwnd, bool active, u32) -> u32 {
        guest_activations.emplace_back(hwnd, active);
        return 1u;
    });
    char executable[4096];
    uint32_t length = sizeof(executable);
    ASSERT_EQ(_NSGetExecutablePath(executable, &length), 0);
    int sockets[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), 0);
    fcntl(sockets[0], F_SETFL, O_NONBLOCK);
    extern char** environ;
    std::vector<std::string> environment;
    for (char** e = environ; *e; ++e) {
        const std::string item(*e);
        if (!item.starts_with("VITREO_MACOS_PROCESS_ROLE=") &&
            !item.starts_with("VITREO_MACOS_APP_SESSION=") &&
            !item.starts_with("GTEST_TOTAL_SHARDS=") &&  // the child runs one named test
            !item.starts_with("GTEST_SHARD_") &&
            !item.starts_with("VITREO_DOCK_TEST_FD=")) environment.push_back(item);
    }
    environment.push_back("VITREO_MACOS_PROCESS_ROLE=child");
    environment.push_back("VITREO_MACOS_APP_SESSION=" + ipc::macos_app_identity());
    environment.push_back("VITREO_DOCK_TEST_FD=" + std::to_string(sockets[1]));
    std::vector<char*> env;
    for (auto& item : environment) env.push_back(item.data());
    env.push_back(nullptr);
    char filter[] = "--gtest_filter=CocoaBridgeTest.DockSessionNativeWorker";
    char* argv[] = {executable, filter, nullptr};
    pid_t child = 0;
    ASSERT_EQ(posix_spawn(&child, executable, nullptr, nullptr, argv, env.data()), 0);
    close(sockets[1]);
    const int fd = sockets[0];
    const auto response = [&](double timeout) {
        char value = 0;
        const auto until = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(static_cast<int>(timeout * 1000));
        while (std::chrono::steady_clock::now() < until && read(fd, &value, 1) != 1) run_for(0.02);
        return value;
    };
    EXPECT_EQ(response(5), 'a');
    NSWorkspace* workspace = [NSWorkspace sharedWorkspace];
    NSRunningApplication* finder = [[NSRunningApplication
        runningApplicationsWithBundleIdentifier:@"com.apple.finder"] firstObject];
    ASSERT_NE(finder, nil);
    int interruptions = 0;
    for (int round = 0; round < 3; ++round) {
        // The user was in another application, and clicks the child's window.
        if (@available(macOS 14.0, *)) [NSApp yieldActivationToApplication:finder];
        [finder activateWithOptions:0];
        run_for(0.4);
        guest_activations.clear();
        write(fd, "b", 1);
        run_for(1.2);
        // Someone using the Mac meanwhile can take the screen for a third
        // application; that round says nothing about the menu bar.
        const pid_t front = [[workspace frontmostApplication] processIdentifier];
        if (front != child && front != getpid() && front != [finder processIdentifier] &&
            ++interruptions <= 5) {
            --round;
            continue;
        }
        EXPECT_EQ([[workspace menuBarOwningApplication] processIdentifier], getpid()) << round;
        EXPECT_EQ([[workspace frontmostApplication] processIdentifier], child) << round;
        write(fd, "f", 1);
        EXPECT_EQ(response(1), 'y') << round;
        EXPECT_NE(top_menu(@"Child menu"), nil) << round;
        // Passing activation through is not an activation of this guest.
        EXPECT_TRUE(guest_activations.empty()) << round;
    }
    NSMenu* menu = top_menu(@"Child menu").submenu;
    ASSERT_NE(menu, nil);
    [menu performActionForItemAtIndex:0];
    EXPECT_EQ(response(2), 'k') << "the choice reaches the window's own process";
    // The child ends: this process's own menu returns.
    write(fd, "q", 1);
    close(fd);
    int status = 0;
    EXPECT_EQ(waitpid(child, &status, 0), child);
    run_for(1.3);
    EXPECT_EQ(top_menu(@"Child menu"), nil);
    bridge.set_native_application_activation_callback({});
    [[NSStatusBar systemStatusBar] removeStatusItem:tray];
    // Later tests in this process start from an inactive application.
    if (@available(macOS 14.0, *)) [NSApp yieldActivationToApplication:finder];
    [finder activateWithOptions:0];
    for (int i = 0; i < 100 && [NSApp isActive]; ++i) run_for(0.02);
}
