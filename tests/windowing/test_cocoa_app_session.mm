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
        [NSApp yieldActivationToApplication:finder];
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
    [NSApp yieldActivationToApplication:finder];
    [finder activateWithOptions:0];
    for (int i = 0; i < 100 && [NSApp isActive]; ++i) run_for(0.02);
}
