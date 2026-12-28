// SPDX-License-Identifier: LGPL-2.1-only

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/thread_registry.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace vitreo::ipc {
namespace {

TEST(HwndRegistryTest, AllocatesDesktopWideHandlesAcrossProcesses) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-registry-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    std::array<int, 2> pipe_fds{};
    ASSERT_EQ(::pipe(pipe_fds.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(pipe_fds[0]);
        const u32 handle = hwnd_registry_allocate_handle();
        const ssize_t ignored =
            ::write(pipe_fds[1], &handle, sizeof(handle));
        (void)ignored;
        ::close(pipe_fds[1]);
        ::_exit(handle != 0 ? 0 : 1);
    }

    ::close(pipe_fds[1]);
    const u32 parent_handle = hwnd_registry_allocate_handle();
    u32 child_handle = 0;
    ASSERT_EQ(::read(pipe_fds[0], &child_handle, sizeof(child_handle)),
              static_cast<ssize_t>(sizeof(child_handle)));
    ::close(pipe_fds[0]);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);

    EXPECT_GE(parent_handle, 0x00010000u);
    EXPECT_GE(child_handle, 0x00010000u);
    EXPECT_NE(parent_handle, child_handle);

    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

TEST(HwndRegistryTest, PublishesOwningGuestThreadIdentity) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-identity-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    constexpr u32 hwnd = 0x00123456u;
    constexpr u32 thread_id = 73u;
    hwnd_registry_publish(hwnd, 348, 646, thread_id);
    const auto entry = hwnd_registry_lookup(hwnd);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->hwnd, hwnd);
    EXPECT_EQ(entry->owner_host_pid, static_cast<u32>(::getpid()));
    EXPECT_EQ(entry->owner_guest_thread_id, thread_id);
    EXPECT_EQ(entry->parent_hwnd, 0u);
    EXPECT_EQ(entry->client_w, 348);
    EXPECT_EQ(entry->client_h, 646);

    hwnd_registry_unpublish(hwnd);
    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

// A Tool Help thread snapshot lists the capsule's other processes' threads
// from what each published (ipc/thread_registry.hpp).
TEST(ThreadRegistryTest, PeerSeesPublishedThreadsAndNeverItsOwn) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-thread-registry-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    int ready[2], done[2];
    ASSERT_EQ(::pipe(ready), 0);
    ASSERT_EQ(::pipe(done), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        // The "peer": a registered guest process with three live threads.
        ProcessRegistration registration(root.string(), "peer.exe", "C:\\peer.exe", 0x1004, 0x1000);
        thread_registry_publish({0x1004, 0x1008, 0x100C});
        char byte = 1;
        (void)!::write(ready[1], &byte, 1);
        (void)!::read(done[0], &byte, 1);
        ::_exit(0);
    }
    char byte = 0;
    ASSERT_EQ(::read(ready[0], &byte, 1), 1);
    thread_registry_publish({0x2004});  // this process's own list
    std::vector<u32> seen;
    for (const PeerThread& thread : thread_registry_peers()) {
        EXPECT_EQ(thread.process_id, 0x1000u);
        seen.push_back(thread.thread_id);
    }
    EXPECT_EQ(seen, (std::vector<u32>{0x1004, 0x1008, 0x100C}));
    (void)!::write(done[1], &byte, 1);
    int status = 0;
    (void)::waitpid(child, &status, 0);
    // A dead process's threads are gone with it.
    EXPECT_TRUE(thread_registry_peers().empty());

    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

// The state another process's GetWindowText / GetClassName / GetWindowLong /
// GetWindowRect / GetWindowInfo / GetWindowPlacement answer from
// (tests/oracle_data/cross_process_find_window_probe64.expected).
TEST(HwndRegistryTest, PublishesIdentityTitleChangesAndAttributesForPeers) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-attrs-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    constexpr u32 hwnd = 0x00223344u;
    EXPECT_FALSE(hwnd_registry_identity(hwnd).has_value());
    EXPECT_FALSE(hwnd_registry_attributes(hwnd).has_value());
    hwnd_registry_publish(hwnd, 384, 261, 73u, "vitreoProbeGameWnd", "Probe Game Window");
    auto identity = hwnd_registry_identity(hwnd);
    ASSERT_TRUE(identity.has_value());
    EXPECT_EQ(identity->class_name, "vitreoProbeGameWnd");
    EXPECT_EQ(identity->title, "Probe Game Window");
    // Published, but no attributes yet.
    EXPECT_FALSE(hwnd_registry_attributes(hwnd).has_value());

    // A geometry-only publish keeps the identity; SetWindowText replaces the
    // title, including with an empty one.
    hwnd_registry_publish(hwnd, 400, 300, 73u);
    hwnd_registry_set_title(hwnd, "Renamed");
    identity = hwnd_registry_identity(hwnd);
    ASSERT_TRUE(identity.has_value());
    EXPECT_EQ(identity->class_name, "vitreoProbeGameWnd");
    EXPECT_EQ(identity->title, "Renamed");
    EXPECT_TRUE(hwnd_registry_find_window({}, "Renamed").has_value());
    EXPECT_FALSE(hwnd_registry_find_window({}, "Probe Game Window").has_value());
    hwnd_registry_set_title(hwnd, "");
    EXPECT_EQ(hwnd_registry_identity(hwnd)->title, "");

    HwndRegistryAttributes a;
    a.style = 0x14CF0000u;
    a.ex_style = 0x100u;
    a.left = 50; a.top = 60; a.right = 450; a.bottom = 360;
    a.normal_left = 50; a.normal_top = 60; a.normal_right = 450; a.normal_bottom = 360;
    a.client_x = 8; a.client_y = 31;
    a.hinstance = 0x7ff712340000ull;
    a.ctrl_id = 7;
    a.class_style = 3;
    a.user_data = 0x77;
    a.class_atom = 0xC123;
    a.enabled = false;
    a.minimized = true;
    a.maximized = false;
    a.unicode = true;
    a.game = true;
    hwnd_registry_set_attributes(hwnd, a);
    const auto got = hwnd_registry_attributes(hwnd);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->style, a.style);
    EXPECT_EQ(got->ex_style, a.ex_style);
    EXPECT_EQ(got->left, 50); EXPECT_EQ(got->top, 60);
    EXPECT_EQ(got->right, 450); EXPECT_EQ(got->bottom, 360);
    EXPECT_EQ(got->normal_right, 450);
    EXPECT_EQ(got->client_x, 8); EXPECT_EQ(got->client_y, 31);
    EXPECT_EQ(got->hinstance, a.hinstance);
    EXPECT_EQ(got->ctrl_id, 7u);
    EXPECT_EQ(got->user_data, 0x77u);
    EXPECT_EQ(got->class_atom, 0xC123u);
    EXPECT_FALSE(got->enabled);
    EXPECT_TRUE(got->minimized);
    EXPECT_FALSE(got->maximized);
    EXPECT_TRUE(got->unicode);
    EXPECT_TRUE(got->game);

    // A later geometry publish does not clobber them; destroying the window
    // removes them.
    hwnd_registry_publish(hwnd, 800, 600, 73u);
    EXPECT_EQ(hwnd_registry_attributes(hwnd)->user_data, 0x77u);
    // The pointer changes alone, and whoever watches the scene hears of it.
    EXPECT_FALSE(hwnd_registry_attributes(hwnd)->pointer_hidden);
    const auto scene = hwnd_registry_scene_generation();
    hwnd_registry_set_pointer_hidden(hwnd, true);
    EXPECT_NE(hwnd_registry_scene_generation(), scene);
    EXPECT_TRUE(hwnd_registry_attributes(hwnd)->pointer_hidden);
    EXPECT_EQ(hwnd_registry_attributes(hwnd)->user_data, 0x77u);
    hwnd_registry_set_pointer_hidden(hwnd, false);
    EXPECT_FALSE(hwnd_registry_attributes(hwnd)->pointer_hidden);
    hwnd_registry_unpublish(hwnd);
    EXPECT_FALSE(hwnd_registry_attributes(hwnd).has_value());
    EXPECT_FALSE(hwnd_registry_identity(hwnd).has_value());

    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

TEST(HwndRegistryTest, PreservesPrimaryGuestThreadIdentityWithoutPidRemap) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-primary-tid-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    constexpr u32 hwnd = 0x00123458u;
    hwnd_registry_publish(hwnd, 100, 100, /*owner_guest_thread_id=*/1);
    const auto entry = hwnd_registry_lookup(hwnd);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->owner_guest_thread_id, 1u);

    const u32 a = allocate_system_thread_id();
    const u32 b = allocate_system_thread_id();
    EXPECT_EQ(a, 8u);
    EXPECT_EQ(b, 12u);
    EXPECT_EQ(a % 4u, 0u);
    EXPECT_EQ(b % 4u, 0u);

    hwnd_registry_unpublish(hwnd);
    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

TEST(HwndRegistryTest, ExhaustedOrDamagedThreadCounterNeverRecyclesIdentities) {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() /
        ("vitreo-thread-counter-test-" + std::to_string(::getpid()));
    fs::create_directories(root / "runtime");
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            ::unsetenv("VITREO_IPC_SCOPE");
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{root};
    const auto path = root / "runtime/next-cid";
    // Persistent sentinel past the last client ID. A subsequent allocation
    // must not reset the counter.
    const u32 exhausted = 0x80000000u;
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(&exhausted), sizeof(exhausted));
    }
    EXPECT_EQ(allocate_system_thread_id(), 0u);
    EXPECT_EQ(allocate_system_thread_id(), 0u);
    std::ofstream(path, std::ios::binary | std::ios::trunc).put('x');
    EXPECT_EQ(allocate_system_thread_id(), 0u);
    EXPECT_EQ(fs::file_size(path), 1u);
}

TEST(HwndRegistryTest, TracksCrossProcessParentChangesSeparatelyFromRefresh) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-parent-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);

    constexpr u32 child = 0x00123457u;
    hwnd_registry_publish(child, 800, 600, 7);
    EXPECT_EQ(hwnd_registry_set_parent(child, 0x00120000u), 0u);
    hwnd_registry_publish(child, 348, 646, 7);
    const auto entry = hwnd_registry_lookup(child);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(entry->parent_hwnd, 0x00120000u);
    EXPECT_EQ(entry->client_w, 348);
    EXPECT_EQ(entry->client_h, 646);

    hwnd_registry_unpublish(child);
    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

// =============================================================================
// The in-process query cache.
//
// Every query used to hit the filesystem (steam.exe: ~4% of a core in stat /
// getdirentries from the message loop). The cache must still observe every
// change any process makes: FindWindow is desktop-wide on Windows, and a
// stale answer here is a window that exists but cannot be found, or one that
// is gone but still "exists".
// =============================================================================

namespace {
struct ScopedRegistry {
    std::filesystem::path root;
    explicit ScopedRegistry(const char* tag) {
        root = std::filesystem::temp_directory_path() /
               (std::string("vitreo-hwnd-") + tag + "-" +
                std::to_string(::getpid()));
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        ::setenv("VITREO_IPC_SCOPE", root.c_str(), 1);
    }
    ~ScopedRegistry() {
        (void)::unsetenv("VITREO_IPC_SCOPE");
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};
} // namespace

TEST(HwndRegistryTest, CachedQueriesObserveEveryInProcessChange) {
    ScopedRegistry scope("cache-local");
    constexpr u32 a = 0x00200001u;
    constexpr u32 p = 0x00200002u;
    hwnd_registry_publish(a, 100, 50, 7, "Alpha", "One");
    hwnd_registry_publish(p, 300, 200, 7, "Parent", "P");

    // Warm every cache path: lookup, is_window (negative), find hit and miss.
    ASSERT_TRUE(hwnd_registry_lookup(a).has_value());
    EXPECT_FALSE(hwnd_registry_is_window(0x00200099u));
    ASSERT_TRUE(hwnd_registry_find_window("alpha", "ONE").has_value())
        << "Learn FindWindow: class and title compare case-insensitively";
    EXPECT_FALSE(hwnd_registry_find_window("Alpha", "Two").has_value());

    // Retitle (record rewritten by rename, same size).
    hwnd_registry_publish(a, 100, 50, 7, "Alpha", "Two");
    EXPECT_FALSE(hwnd_registry_find_window("Alpha", "One").has_value());
    ASSERT_TRUE(hwnd_registry_find_window("Alpha", "Two").has_value());
    EXPECT_EQ(hwnd_registry_find_window("Alpha", "Two")->hwnd, a);

    // Geometry-only publish keeps identity (empty fields carry forward).
    hwnd_registry_publish(a, 120, 60, 7);
    const auto resized = hwnd_registry_lookup(a);
    ASSERT_TRUE(resized.has_value());
    EXPECT_EQ(resized->client_w, 120);
    EXPECT_EQ(resized->client_h, 60);
    ASSERT_TRUE(hwnd_registry_find_window("Alpha", "Two").has_value());

    // Sidecars are rewritten IN PLACE with the same size: each change must
    // be visible to the very next query.
    EXPECT_TRUE(hwnd_registry_lookup(a)->visible);
    hwnd_registry_set_visible(a, false);
    EXPECT_FALSE(hwnd_registry_lookup(a)->visible);
    EXPECT_EQ(hwnd_registry_lookup(a)->parent_hwnd, 0u);
    EXPECT_EQ(hwnd_registry_set_parent(a, p), 0u);
    EXPECT_EQ(hwnd_registry_lookup(a)->parent_hwnd, p);
    EXPECT_EQ(hwnd_registry_lookup(a)->present_host_pid, 0u);
    hwnd_registry_set_present_host(a, 4242);
    EXPECT_EQ(hwnd_registry_lookup(a)->present_host_pid, 4242u);
    const auto all = hwnd_registry_enumerate();
    ASSERT_EQ(all.size(), 2u);
    EXPECT_EQ(all[0].hwnd, a);
    EXPECT_EQ(all[0].parent_hwnd, p);
    EXPECT_FALSE(all[0].visible);

    // A new window appears to a query that previously missed it.
    constexpr u32 b = 0x00200003u;
    EXPECT_FALSE(hwnd_registry_is_window(b));
    hwnd_registry_publish(b, 10, 10, 7, "Beta", "B");
    EXPECT_TRUE(hwnd_registry_is_window(b));
    EXPECT_EQ(hwnd_registry_find_window("Beta", "")->hwnd, b);

    // Destroyed: gone from lookup, FindWindow and enumeration at once.
    hwnd_registry_unpublish(a);
    EXPECT_FALSE(hwnd_registry_lookup(a).has_value());
    EXPECT_FALSE(hwnd_registry_is_window(a));
    EXPECT_FALSE(hwnd_registry_find_window("Alpha", "").has_value());
    EXPECT_EQ(hwnd_registry_enumerate().size(), 2u);
    hwnd_registry_unpublish(b);
    hwnd_registry_unpublish(p);
    EXPECT_TRUE(hwnd_registry_enumerate().empty());
}

// The brief's hard case: an in-place rewrite of the same size that lands in
// the same timestamp tick as the previous one. Toggle visibility as fast as
// possible with a cached read between every write.
TEST(HwndRegistryTest, SameSizeInPlaceRewriteWithinOneTickIsObserved) {
    ScopedRegistry scope("cache-tick");
    constexpr u32 a = 0x00210001u;
    hwnd_registry_publish(a, 100, 50, 7, "Tick", "T");
    ASSERT_TRUE(hwnd_registry_lookup(a).has_value());
    for (int i = 0; i < 500; ++i) {
        const bool visible = (i & 1) != 0;
        hwnd_registry_set_visible(a, visible);
        const auto e = hwnd_registry_lookup(a);
        ASSERT_TRUE(e.has_value());
        ASSERT_EQ(e->visible, visible) << "iteration " << i;
        hwnd_registry_set_present_host(a, static_cast<u32>(i));
        ASSERT_EQ(hwnd_registry_lookup(a)->present_host_pid,
                  static_cast<u32>(i)) << "iteration " << i;
    }
    hwnd_registry_unpublish(a);
}

// Changes made by ANOTHER process: create, retitle, hide, reparent, destroy,
// and finally the owner dying. The child runs each step on command so the
// parent's cached view is checked after every one.
TEST(HwndRegistryTest, CachedQueriesObserveChangesMadeByAnotherProcess) {
    ScopedRegistry scope("cache-peer");
    constexpr u32 a = 0x00220001u;
    constexpr u32 p = 0x00220002u;
    hwnd_registry_publish(p, 1, 1, 7, "PeerParent", "PP");

    std::array<int, 2> to_child{};
    std::array<int, 2> to_parent{};
    ASSERT_EQ(::pipe(to_child.data()), 0);
    ASSERT_EQ(::pipe(to_parent.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(to_child[1]);
        ::close(to_parent[0]);
        char cmd = 0;
        auto ack = [&] { (void)::write(to_parent[1], "k", 1); };
        ack();  // hello: the parent waits for it before issuing commands
        while (::read(to_child[0], &cmd, 1) == 1) {
            switch (cmd) {
                case 'c': hwnd_registry_publish(a, 20, 30, 9, "Peer", "First"); break;
                case 't': hwnd_registry_publish(a, 20, 30, 9, "Peer", "Second"); break;
                case 'h': hwnd_registry_set_visible(a, false); break;
                case 'r': (void)hwnd_registry_set_parent(a, p); break;
                case 'o': hwnd_registry_publish(0x00220003u, 5, 5, 9, "Other", "O"); break;
                case 'd': hwnd_registry_unpublish(a); break;
                case 'q': ack(); ::_exit(0);
                default: break;
            }
            ack();
        }
        ::_exit(0);
    }
    ::close(to_child[0]);
    ::close(to_parent[1]);
    auto step = [&](char cmd) {
        ASSERT_EQ(::write(to_child[1], &cmd, 1), 1);
        char k = 0;
        ASSERT_EQ(::read(to_parent[0], &k, 1), 1) << "command " << cmd;
    };
    {
        char hello = 0;
        ASSERT_EQ(::read(to_parent[0], &hello, 1), 1);
    }

    // Warm the cache on a miss first: the window does not exist yet.
    EXPECT_FALSE(hwnd_registry_is_window(a));
    EXPECT_FALSE(hwnd_registry_find_window("Peer", "").has_value());

    step('c');
    const auto created = hwnd_registry_lookup(a);
    ASSERT_TRUE(created.has_value());
    EXPECT_EQ(created->owner_host_pid, static_cast<u32>(child));
    EXPECT_EQ(created->owner_guest_thread_id, 9u);
    EXPECT_TRUE(created->visible);
    EXPECT_EQ(hwnd_registry_find_window("Peer", "First")->hwnd, a);
    EXPECT_EQ(hwnd_registry_live_peer_owners(),
              std::vector<u32>{static_cast<u32>(child)});

    step('t');
    EXPECT_FALSE(hwnd_registry_find_window("Peer", "First").has_value());
    EXPECT_EQ(hwnd_registry_find_window("Peer", "Second")->hwnd, a);

    step('h');
    EXPECT_FALSE(hwnd_registry_lookup(a)->visible);

    step('r');
    EXPECT_EQ(hwnd_registry_lookup(a)->parent_hwnd, p);

    step('o');
    EXPECT_EQ(hwnd_registry_enumerate().size(), 3u);
    EXPECT_TRUE(hwnd_registry_is_window(0x00220003u));

    step('d');
    EXPECT_FALSE(hwnd_registry_lookup(a).has_value());
    EXPECT_FALSE(hwnd_registry_find_window("Peer", "").has_value());
    EXPECT_EQ(hwnd_registry_enumerate().size(), 2u);

    // The owner dies: its remaining window no longer exists.
    EXPECT_TRUE(hwnd_registry_is_window(0x00220003u));
    step('q');
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_FALSE(hwnd_registry_is_window(0x00220003u));
    EXPECT_FALSE(hwnd_registry_find_window("Other", "").has_value());
    EXPECT_TRUE(hwnd_registry_live_peer_owners().empty());
    ::close(to_child[1]);
    ::close(to_parent[0]);
    hwnd_registry_unpublish(p);
}

// GetForegroundWindow/GetGUIThreadInfo read the foreground through a cache
// keyed by the registry generation. A peer process making its window active,
// this process taking it back, and the peer exiting must each show on the very
// next query, with no staleness window. Also prints the per-query cost
// (run with VITREO_HWND_FOREGROUND_CACHE=0 for the uncached A/B number).
TEST(HwndRegistryTest, ForegroundQueriesObservePeerActivationAndExitAtOnce) {
    ScopedRegistry scope("foreground-peer");
    constexpr u32 mine = 0x00240001u;
    constexpr u32 theirs = 0x00240002u;
    hwnd_registry_publish(mine, 10, 10, 3, "Mine", "M");
    EXPECT_FALSE(hwnd_registry_foreground().has_value());
    hwnd_registry_set_foreground(mine);
    EXPECT_EQ(hwnd_registry_foreground(), std::optional<u32>{mine});

    std::array<int, 2> to_child{};
    std::array<int, 2> to_parent{};
    ASSERT_EQ(::pipe(to_child.data()), 0);
    ASSERT_EQ(::pipe(to_parent.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(to_child[1]);
        ::close(to_parent[0]);
        char cmd = 0;
        auto ack = [&] { (void)::write(to_parent[1], "k", 1); };
        ack();
        while (::read(to_child[0], &cmd, 1) == 1) {
            switch (cmd) {
                case 'p': hwnd_registry_publish(theirs, 20, 20, 4, "Theirs", "T"); break;
                case 'f': hwnd_registry_set_foreground(theirs); break;
                case 'q': ack(); ::_exit(0);
                default: break;
            }
            ack();
        }
        ::_exit(0);
    }
    ::close(to_child[0]);
    ::close(to_parent[1]);
    auto step = [&](char cmd) {
        ASSERT_EQ(::write(to_child[1], &cmd, 1), 1);
        char k = 0;
        ASSERT_EQ(::read(to_parent[0], &k, 1), 1) << "command " << cmd;
    };
    {
        char hello = 0;
        ASSERT_EQ(::read(to_parent[0], &hello, 1), 1);
    }

    step('p');
    // Publishing a window does not activate it.
    EXPECT_EQ(hwnd_registry_foreground(), std::optional<u32>{mine});
    for (int round = 0; round < 50; ++round) {
        step('f');
        ASSERT_EQ(hwnd_registry_foreground(), std::optional<u32>{theirs}) << round;
        ASSERT_EQ(hwnd_registry_foreground(), std::optional<u32>{theirs}) << round;
        hwnd_registry_set_foreground(mine);
        ASSERT_EQ(hwnd_registry_foreground(), std::optional<u32>{mine}) << round;
    }
    step('f');
    EXPECT_EQ(hwnd_registry_foreground(), std::optional<u32>{theirs});

    constexpr int kCalls = 20000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kCalls; ++i) {
        ASSERT_EQ(hwnd_registry_foreground(), std::optional<u32>{theirs});
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    std::printf("[foreground-bench] cache=%s %.0f ns/call\n",
                ::getenv("VITREO_HWND_FOREGROUND_CACHE") != nullptr &&
                        ::getenv("VITREO_HWND_FOREGROUND_CACHE")[0] == '0'
                    ? "off" : "on",
                static_cast<double>(ns) / kCalls);

    // The active window's process exits: the next live window in the history
    // is the foreground window again, on the next query.
    step('q');
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_EQ(hwnd_registry_foreground(), std::optional<u32>{mine});
    hwnd_registry_unpublish(mine);
    EXPECT_FALSE(hwnd_registry_foreground().has_value());
    ::close(to_child[1]);
    ::close(to_parent[0]);
}

// Two registries in one process: switching VITREO_IPC_SCOPE switches the
// registry the cache describes, and nothing leaks across.
TEST(HwndRegistryTest, SwitchingScopeSwitchesRegistry) {
    namespace fs = std::filesystem;
    const fs::path root1 = fs::temp_directory_path() /
        ("vitreo-hwnd-scope1-" + std::to_string(::getpid()));
    const fs::path root2 = fs::temp_directory_path() /
        ("vitreo-hwnd-scope2-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root1, ec);
    fs::remove_all(root2, ec);
    constexpr u32 a = 0x00230001u;
    constexpr u32 b = 0x00230002u;

    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root1.c_str(), 1), 0);
    hwnd_registry_publish(a, 1, 1, 7, "ScopeA", "A");
    ASSERT_TRUE(hwnd_registry_is_window(a));
    ASSERT_TRUE(hwnd_registry_find_window("ScopeA", "").has_value());

    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root2.c_str(), 1), 0);
    EXPECT_FALSE(hwnd_registry_is_window(a));
    EXPECT_FALSE(hwnd_registry_find_window("ScopeA", "").has_value());
    hwnd_registry_publish(b, 1, 1, 7, "ScopeB", "B");
    EXPECT_TRUE(hwnd_registry_is_window(b));
    EXPECT_EQ(hwnd_registry_enumerate().size(), 1u);

    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root1.c_str(), 1), 0);
    EXPECT_TRUE(hwnd_registry_is_window(a));
    EXPECT_FALSE(hwnd_registry_is_window(b));
    EXPECT_EQ(hwnd_registry_enumerate().size(), 1u);

    (void)::unsetenv("VITREO_IPC_SCOPE");
    EXPECT_FALSE(hwnd_registry_is_window(a));
    fs::remove_all(root1, ec);
    fs::remove_all(root2, ec);
}

// Shell properties (SHGetPropertyStoreForWindow) belong to the window, so a
// peer process sees and edits the same values
// (window_propstore_probe64.expected "peer-store", "after-peer").
TEST(HwndRegistryTest, ShellPropertiesAreSharedAcrossProcessesAndDieWithTheWindow) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-hwnd-shellprops-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root / "runtime" / "hwnds", ec);
    ASSERT_EQ(::setenv("VITREO_IPC_SCOPE", root.c_str(), 1), 0);
    constexpr u32 hwnd = 0x00012345u;
    WindowShellProperty aumid;
    aumid.fmtid[0] = 0x55;
    aumid.pid = 5;
    aumid.text = u"Vitreo.Probe.Window";
    ASSERT_TRUE(hwnd_registry_update_shell_properties(
        hwnd, [&](std::vector<WindowShellProperty>& values) { values.push_back(aumid); }));

    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const auto seen = hwnd_registry_shell_properties(hwnd);
        const bool ok = seen.size() == 1 && seen[0].text == u"Vitreo.Probe.Window" &&
            hwnd_registry_update_shell_properties(
                hwnd, [](std::vector<WindowShellProperty>& values) {
                    WindowShellProperty relaunch;
                    relaunch.fmtid[0] = 0x55;
                    relaunch.pid = 2;
                    relaunch.text = u"Vitreo.Probe.FromPeer";
                    values.push_back(relaunch);
                });
        ::_exit(ok ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);

    const auto values = hwnd_registry_shell_properties(hwnd);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values[0].pid, 5u);
    EXPECT_EQ(values[0].text, u"Vitreo.Probe.Window");
    EXPECT_EQ(values[1].pid, 2u);
    EXPECT_EQ(values[1].text, u"Vitreo.Probe.FromPeer");

    hwnd_registry_unpublish(hwnd);
    EXPECT_TRUE(hwnd_registry_shell_properties(hwnd).empty());

    (void)::unsetenv("VITREO_IPC_SCOPE");
    fs::remove_all(root, ec);
}

// The desktop's Z order is one list: a window raised by one process goes above
// the windows of every other, topmost windows stay above the rest, and the
// windows of a process that is gone are not on it.
TEST(HwndRegistryTest, TopLevelOrderIsOneListForEveryProcess) {
    ScopedRegistry scope("top-level-order");
    using Order = std::vector<u32>;
    constexpr u32 a = 0x00250001u, b = 0x00250002u, bar = 0x00250003u;
    constexpr u32 theirs = 0x00250010u;
    for (const u32 hwnd : {a, b, bar}) hwnd_registry_publish(hwnd, 10, 10, 3, "Mine", "M");
    ASSERT_TRUE(hwnd_registry_place_top_level({a}, 0, {{a, false}}));
    ASSERT_TRUE(hwnd_registry_place_top_level({b}, 0, {{a, false}, {b, false}}));
    ASSERT_TRUE(hwnd_registry_place_top_level({bar}, 0, {{a, false}, {b, false}, {bar, true}}));
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, b, a}));

    std::array<int, 2> to_child{}, to_parent{};
    ASSERT_EQ(::pipe(to_child.data()), 0);
    ASSERT_EQ(::pipe(to_parent.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(to_child[1]);
        ::close(to_parent[0]);
        hwnd_registry_publish(theirs, 20, 20, 4, "Theirs", "T");
        const bool placed = hwnd_registry_place_top_level({theirs}, 0, {{theirs, false}});
        (void)::write(to_parent[1], placed ? "k" : "n", 1);
        char cmd = 0;
        (void)::read(to_child[0], &cmd, 1);
        ::_exit(0);
    }
    ::close(to_child[0]);
    ::close(to_parent[1]);
    char reply = 0;
    ASSERT_EQ(::read(to_parent[0], &reply, 1), 1);
    ASSERT_EQ(reply, 'k');
    // Above this process's normal windows, below its topmost one.
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, theirs, b, a}));

    const std::vector<TopLevelBand> mine{{a, false}, {b, false}, {bar, true}};
    ASSERT_TRUE(hwnd_registry_place_top_level({a}, 0, mine));  // HWND_TOP
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, a, theirs, b}));
    ASSERT_TRUE(hwnd_registry_place_top_level({a}, 1, mine));  // HWND_BOTTOM
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, theirs, b, a}));
    ASSERT_TRUE(hwnd_registry_place_top_level({a}, theirs, mine));  // below another process's
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, theirs, a, b}));
    // An owner raised with its owned window keeps the two together.
    ASSERT_TRUE(hwnd_registry_place_top_level({b, a}, 0, mine));
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar, b, a, theirs}));
    // A window that lost WS_EX_TOPMOST no longer holds others down.
    ASSERT_TRUE(hwnd_registry_place_top_level(
        {bar}, 1, {{a, false}, {b, false}, {bar, false}}));
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{b, a, theirs, bar}));

    // Raising what is already on top is not a change: readers keep their cache.
    const auto generation = hwnd_registry_scene_generation();
    ASSERT_TRUE(hwnd_registry_place_top_level({b}, 0, {{a, false}, {b, false}, {bar, false}}));
    EXPECT_EQ(hwnd_registry_scene_generation(), generation);

    hwnd_registry_remove_top_level(a);
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{b, theirs, bar}));
    ASSERT_EQ(::write(to_child[1], "q", 1), 1);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{b, bar}));
    hwnd_registry_unpublish(b);
    EXPECT_EQ(hwnd_registry_top_level_order(), (Order{bar}));
    ::close(to_child[1]);
    ::close(to_parent[0]);
}

// SetWinEventHook(idProcess, idThread): the raising process asks which others
// want an event. Its own registrations are not among them, and a listener that
// is gone receives nothing.
TEST(HwndRegistryTest, WinEventPeersMatchRangeProcessAndThread) {
    ScopedRegistry scope("win-event-peers");
    std::array<int, 2> to_child{}, to_parent{};
    ASSERT_EQ(::pipe(to_child.data()), 0);
    ASSERT_EQ(::pipe(to_parent.data()), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(to_child[1]);
        ::close(to_parent[0]);
        const u32 self = static_cast<u32>(::getpid());
        hwnd_registry_add_win_event_listener({self, 0x0003, 0x0003, 0, 0, 1});
        hwnd_registry_add_win_event_listener({self, 0x8002, 0x8003, 400, 0, 2});
        hwnd_registry_add_win_event_listener({self, 0x800B, 0x800B, 0, 77, 3});
        (void)::write(to_parent[1], "k", 1);
        char cmd = 0;
        while (::read(to_child[0], &cmd, 1) == 1 && cmd == 'u') {
            hwnd_registry_remove_win_event_listener(1);
            (void)::write(to_parent[1], "k", 1);
        }
        ::_exit(0);
    }
    ::close(to_child[0]);
    ::close(to_parent[1]);
    char reply = 0;
    ASSERT_EQ(::read(to_parent[0], &reply, 1), 1);
    const std::vector<u32> peer{static_cast<u32>(child)};
    const std::vector<u32> nobody;
    hwnd_registry_add_win_event_listener({static_cast<u32>(::getpid()), 1, 0x7FFFFFFF, 0, 0, 1});

    EXPECT_EQ(hwnd_registry_win_event_peers(0x0003, 4, 5), peer);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x0004, 4, 5), nobody);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x8002, 400, 5), peer);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x8003, 404, 5), nobody);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x800B, 4, 77), peer);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x800B, 4, 5), nobody);

    ASSERT_EQ(::write(to_child[1], "u", 1), 1);
    ASSERT_EQ(::read(to_parent[0], &reply, 1), 1);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x0003, 4, 5), nobody);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x8002, 400, 5), peer);

    ASSERT_EQ(::write(to_child[1], "q", 1), 1);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_EQ(hwnd_registry_win_event_peers(0x8002, 400, 5), nobody);
    ::close(to_child[1]);
    ::close(to_parent[0]);
}

TEST(HwndRegistryTest, ShellPropertiesWithoutAScopeAreProcessLocal) {
    ASSERT_EQ(::unsetenv("VITREO_IPC_SCOPE"), 0);
    constexpr u32 hwnd = 0x00054321u;
    EXPECT_TRUE(hwnd_registry_shell_properties(hwnd).empty());
    ASSERT_TRUE(hwnd_registry_update_shell_properties(
        hwnd, [](std::vector<WindowShellProperty>& values) {
            values.push_back({{}, 9, u"-1"});
        }));
    ASSERT_EQ(hwnd_registry_shell_properties(hwnd).size(), 1u);
    hwnd_registry_unpublish(hwnd);
    EXPECT_TRUE(hwnd_registry_shell_properties(hwnd).empty());
}

} // namespace
} // namespace vitreo::ipc
