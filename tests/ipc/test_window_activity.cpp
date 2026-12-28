// SPDX-License-Identifier: LGPL-2.1-only
// Expected values: Learn "Quality of Service", the classification table.

#include "ipc/hwnd_registry.hpp"
#include "ipc/process_registry.hpp"
#include "ipc/window_activity.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>

#include <unistd.h>

namespace vitreo::ipc {
namespace {

using A = WindowActivity;

// store (4) -> launcher (8) -> browser (12) -> renderer (16)
//                           -> game (20) -> crash handler (24)
//           -> store renderer (28);  service (32) has no parent.
const std::vector<ActivityProcess> kTree = {
    {4, 0}, {8, 4}, {12, 8}, {16, 12}, {20, 8}, {24, 20}, {28, 4}, {32, 0}};

ActivityWindow window(u32 owner, bool visible, i32 left, i32 top, i32 right,
                      i32 bottom, bool focused = false,
                      bool minimized = false) {
    return {owner, visible, minimized, focused, left, top, right, bottom};
}

A level(u32 pid, const std::vector<ActivityWindow>& windows) {
    return classify_window_activity(pid, false, kTree, windows);
}

TEST(WindowActivityTest, FocusVisibilityAndDescent) {
    const std::vector<ActivityWindow> windows = {
        window(4, true, 0, 0, 800, 600),
        window(12, false, 0, 0, 500, 500),
        window(20, true, 100, 100, 1200, 1000, /*focused=*/true)};
    EXPECT_EQ(level(20, windows), A::High);          // in focus
    EXPECT_EQ(level(24, windows), A::High);          // descendant of it
    EXPECT_EQ(level(4, windows), A::Medium);         // partly visible
    EXPECT_EQ(level(28, windows), A::Medium);        // its descendant
    EXPECT_EQ(level(12, windows), A::Low);           // hidden window
    EXPECT_EQ(level(16, windows), A::Low);           // nearest owner decides
    EXPECT_EQ(level(8, windows), A::Medium);         // no window: its parent's
    EXPECT_EQ(level(32, windows), A::Unclassified);  // background service
}

TEST(WindowActivityTest, MinimizedAndCoveredWindowsAreLow) {
    const ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    EXPECT_EQ(level(4, {game, window(4, true, 10, 10, 800, 600)}), A::Low);
    EXPECT_EQ(level(4, {game, window(4, true, 0, 0, 1920, 1080)}), A::Low);
    EXPECT_EQ(level(4, {game, window(4, true, 10, 10, 1921, 600)}), A::Medium);
    EXPECT_EQ(level(4, {game, window(4, true, 3000, 0, 3800, 600, false, true)}),
              A::Low);
    // One visible window is enough, in either order.
    EXPECT_EQ(level(4, {game, window(4, false, 0, 0, 1, 1),
                        window(4, true, 3000, 0, 3800, 600)}), A::Medium);
    EXPECT_EQ(level(4, {game, window(4, true, 3000, 0, 3800, 600),
                        window(4, false, 0, 0, 1, 1)}), A::Medium);
    // A minimized focused window covers nothing.
    EXPECT_EQ(level(4, {window(20, true, 0, 0, 1920, 1080, true, true),
                        window(4, true, 10, 10, 800, 600)}), A::Medium);
}

// Not a Windows level: what nobody can see makes room for a game in focus.
TEST(WindowActivityTest, HiddenProcessesBehindAGameAreBackground) {
    ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    const std::vector<ActivityWindow> others = {
        window(4, true, 10, 10, 800, 600), window(12, false, 0, 0, 500, 500)};
    const auto level_with = [&](u32 pid, bool is_game) {
        game.game = is_game;
        std::vector<ActivityWindow> all = others;
        all.push_back(game);
        return level(pid, all);
    };
    for (const u32 pid : {12u, 16u, 28u}) {
        EXPECT_EQ(level_with(pid, false), A::Low) << pid;
        EXPECT_EQ(level_with(pid, true), A::Background) << pid;
    }
    // The launcher and the store started the game and answer it.
    EXPECT_EQ(level_with(8, true), A::Low);
    EXPECT_EQ(level_with(4, true), A::Low);
    EXPECT_EQ(level_with(20, true), A::High);
    EXPECT_EQ(level_with(24, true), A::High);
    EXPECT_EQ(level_with(32, true), A::Unclassified);
    // Something of the store's is still on the screen: it stays as it was.
    game.right = 700;
    EXPECT_EQ(level_with(28, true), A::Medium);
    // A game that is not in focus asks for nothing.
    game.focused = false;
    EXPECT_EQ(level_with(12, true), A::Unclassified);
    ActivityWindow store = window(4, true, 0, 0, 1920, 1080, true);
    EXPECT_EQ(level(32, {game, store}), A::Unclassified);
    // Parents in a loop end the search for who started the game.
    const std::vector<ActivityProcess> loop = {{4, 0}, {8, 20}, {20, 8}};
    game = window(20, true, 0, 0, 1920, 1080, true);
    game.game = true;
    EXPECT_EQ(classify_window_activity(4, false, loop, {game, others[0]}),
              A::Background);
}

TEST(WindowActivityTest, HelpersOfTheFocusedProcessStayHigh) {
    // A helper with a hidden window of its own still works for the window in
    // focus, and so does a game started from a focused launcher.
    const std::vector<ActivityWindow> windows = {
        window(4, true, 0, 0, 800, 600, true),
        window(12, false, 0, 0, 500, 500)};
    for (const u32 pid : {4u, 8u, 12u, 16u, 20u, 24u, 28u}) {
        EXPECT_EQ(level(pid, windows), A::High) << pid;
    }
}

TEST(WindowActivityTest, AudibleProcessIsHigh) {
    const std::vector<ActivityWindow> windows = {
        window(20, true, 0, 0, 1920, 1080, true), window(4, false, 0, 0, 1, 1)};
    EXPECT_EQ(classify_window_activity(4, true, kTree, windows), A::High);
    EXPECT_EQ(classify_window_activity(32, true, kTree, {}), A::High);
}

TEST(WindowActivityTest, WhatDoesNoWorkForTheFocusedGameIsBehindIt) {
    ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    const ActivityWindow store = window(4, true, 0, 0, 800, 600);
    EXPECT_FALSE(behind_focused_game(4, A::Low, {store, game}));  // not a game
    game.game = true;
    for (const A a : {A::Unclassified, A::Medium, A::Low, A::Background}) {
        EXPECT_TRUE(behind_focused_game(4, a, {store, game}));
        EXPECT_FALSE(behind_focused_game(20, a, {store, game}));  // the game
    }
    // The game's helpers, and whoever is playing sound.
    EXPECT_FALSE(behind_focused_game(24, A::High, {store, game}));
    game.focused = false;
    EXPECT_FALSE(behind_focused_game(4, A::Low, {store, game}));
    EXPECT_FALSE(behind_focused_game(4, A::Low, {}));
}

TEST(WindowActivityTest, OnlyTheOwnerOfAFocusedGameWindowIsTheFrontGame) {
    ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    EXPECT_FALSE(owns_focused_game(20, {game}));  // in focus, not a game
    game.game = true;
    EXPECT_TRUE(owns_focused_game(20, {window(4, true, 0, 0, 9, 9), game}));
    EXPECT_FALSE(owns_focused_game(24, {game}));  // its crash handler
    game.focused = false;
    EXPECT_FALSE(owns_focused_game(20, {game}));
    EXPECT_FALSE(owns_focused_game(20, {}));
}

TEST(WindowActivityTest, NobodyWaitsForHiddenPagesUnlessTheGameShowsThePointer) {
    ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    game.game = true;
    EXPECT_FALSE(draws_for_nobody(A::Background, {game}));  // an overlay may be open
    game.pointer_hidden = true;
    EXPECT_TRUE(draws_for_nobody(A::Background, {window(4, true, 0, 0, 9, 9), game}));
    // The game's own helpers, its store, and what is still to be seen.
    for (const A a : {A::Unclassified, A::High, A::Medium, A::Low}) {
        EXPECT_FALSE(draws_for_nobody(a, {game}));
    }
    game.focused = false;
    EXPECT_FALSE(draws_for_nobody(A::Background, {game}));
    EXPECT_FALSE(draws_for_nobody(A::Background, {}));
}

TEST(WindowActivityTest, AHelperShowsNoWindowOfItsOwn) {
    const std::vector<ActivityWindow> windows = {
        window(4, true, 0, 0, 800, 600), window(12, false, 0, 0, 500, 500),
        window(20, true, 0, 0, 9, 9, false, /*minimized=*/true)};
    EXPECT_TRUE(shows_window(4, windows));
    EXPECT_FALSE(shows_window(12, windows));  // hidden
    EXPECT_FALSE(shows_window(16, windows));  // none
    EXPECT_TRUE(shows_window(20, windows));   // in the task bar
}

// A page's sound is computed in the page's process and played by another.
TEST(WindowActivityTest, ProcessesUnderOneWindowWorkTogether) {
    const auto with = [](u32 pid, std::vector<ActivityWindow> windows) {
        return work_for_the_same_window(pid, kTree, windows);
    };
    const ActivityWindow store = window(4, true, 0, 0, 800, 600);
    const ActivityWindow browser = window(12, false, 0, 0, 500, 500);
    const ActivityWindow game = window(20, true, 0, 0, 1920, 1080, true);
    using Ids = std::vector<u32>;
    EXPECT_EQ(with(16, {store, browser, game}), Ids({12}));
    EXPECT_EQ(with(12, {store, browser, game}), Ids({16}));
    // The store's own renderer: neither the game nor the browser is the store's.
    EXPECT_EQ(with(28, {store, browser, game}), Ids({4, 8}));
    EXPECT_EQ(with(28, {store, game}), Ids({4, 8, 12, 16}));
    EXPECT_EQ(with(24, {store, game}), Ids({20}));
    EXPECT_EQ(with(28, {game}), Ids());
    EXPECT_EQ(with(32, {store, browser, game}), Ids());
    const std::vector<ActivityProcess> loop = {{4, 8}, {8, 4}, {20, 0}};
    EXPECT_EQ(work_for_the_same_window(4, loop, {game}), Ids());
}

TEST(WindowActivityTest, NoFocusOrBrokenParentChainLowersNobody) {
    EXPECT_EQ(level(4, {window(4, false, 0, 0, 1, 1)}), A::Unclassified);
    EXPECT_EQ(level(4, {}), A::Unclassified);
    // A reused ID can make two processes each other's parent.
    const std::vector<ActivityProcess> loop = {{4, 8}, {8, 4}, {20, 0}};
    EXPECT_EQ(classify_window_activity(
                  4, false, loop, {window(20, true, 0, 0, 9, 9, true)}),
              A::Unclassified);
}

// The registry side: this process's own published windows decide.
TEST(WindowActivityTest, ReadsTheCapsuleRegistries) {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("vitreo-window-activity-test-" + std::to_string(::getpid()));
    fs::remove_all(root);
    struct Scope {
        std::optional<std::string> saved;
        explicit Scope(const std::string& path) {
            if (const char* v = std::getenv("VITREO_IPC_SCOPE")) saved = v;
            ::setenv("VITREO_IPC_SCOPE", path.c_str(), 1);
        }
        ~Scope() {
            if (saved) ::setenv("VITREO_IPC_SCOPE", saved->c_str(), 1);
            else ::unsetenv("VITREO_IPC_SCOPE");
        }
    } const scope(root.string());
    ASSERT_EQ(current_window_activity(false), A::Unclassified);
    EXPECT_EQ(current_window_activity(true), A::High);
    {
        const ProcessRegistration self(root.string(), "app.exe", "C:\\app.exe",
                                       0, guest_process_id());
        ASSERT_TRUE(self.valid());
        constexpr u32 kDesktop = 0xFFFEu, kMessage = 0xFFFFFFFDu;
        const u32 message = hwnd_registry_allocate_handle();
        const u32 main = hwnd_registry_allocate_handle();
        hwnd_registry_publish(message, 0, 0);
        (void)hwnd_registry_set_parent(message, kMessage);
        hwnd_registry_publish(main, 100, 100);
        (void)hwnd_registry_set_parent(main, kDesktop);
        EXPECT_EQ(current_window_activity(false), A::Unclassified);  // no focus
        hwnd_registry_set_foreground(main);
        EXPECT_EQ(current_window_activity(false), A::High);
        EXPECT_FALSE(current_window_standing(true).front_game);  // not a game
        EXPECT_TRUE(current_window_standing(false).shows_window);
        EXPECT_FALSE(current_window_standing(false).draws_for_nobody);
        // Focus on the message-only window stands in for "somewhere else":
        // it is not a window for this purpose, so nothing is in focus.
        hwnd_registry_set_foreground(message);
        EXPECT_EQ(current_window_activity(false), A::Unclassified);
        hwnd_registry_unpublish(main);
        hwnd_registry_unpublish(message);
    }
    fs::remove_all(root);
}

} // namespace
} // namespace vitreo::ipc
