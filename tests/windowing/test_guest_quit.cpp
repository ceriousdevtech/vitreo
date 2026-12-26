// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_guest_quit.cpp
/// @brief Dock Quit: WM_CLOSE to what the user sees (Learn "WM_CLOSE": the
///        application may prompt or decline), then an end-session request
///        only once the whole application has no window left.

#include "windowing/cocoa/guest_quit.hpp"

#include <gtest/gtest.h>

namespace vitreo::windowing {
namespace {

using Windows = std::vector<GuestQuit::Window>;
using Handles = std::vector<std::uint32_t>;

GuestQuit::Output step(GuestQuit& quit, std::uint64_t now, Windows windows,
                       bool peer = false, bool prompt = false) {
    return quit.tick({now, std::move(windows), peer, prompt});
}

TEST(GuestQuit, ClosesEachVisibleWindowOnceThenEndsAnApplicationThatStays) {
    GuestQuit quit;
    quit.begin(0, {{1}, {2}});
    EXPECT_EQ(step(quit, 0, {{1}, {2}}).close, (Handles{1, 2}));
    EXPECT_TRUE(step(quit, 100, {{1}, {2}}).close.empty());
    EXPECT_FALSE(step(quit, 200, {}).end_session);
    EXPECT_FALSE(step(quit, 200 + GuestQuit::kWindowlessMs - 1, {}).end_session);
    EXPECT_TRUE(step(quit, 200 + GuestQuit::kWindowlessMs, {}).end_session);
    EXPECT_FALSE(quit.active());
}

TEST(GuestQuit, WindowThatStaysOpenDeclinesAndNothingIsForced) {
    GuestQuit quit;
    quit.begin(0, {{1}});
    (void)step(quit, 0, {{1}});
    EXPECT_FALSE(step(quit, GuestQuit::kDeclineMs - 1, {{1}}).declined);
    const auto out = step(quit, GuestQuit::kDeclineMs, {{1}});
    EXPECT_TRUE(out.declined);
    EXPECT_FALSE(out.end_session);
    // Over: closing the window later is not a quit any more.
    EXPECT_FALSE(step(quit, 60000, {}).end_session);
    EXPECT_FALSE(step(quit, 90000, {}).end_session);
}

TEST(GuestQuit, PromptMayStayOpenAndIsNeverClosed) {
    GuestQuit quit;
    quit.begin(0, {{1}});
    (void)step(quit, 0, {{1}});
    // The guest's own dialog (2) disables its owner; ten minutes to answer.
    for (std::uint64_t now = 100; now < 600000; now += 1000) {
        const auto out = step(quit, now, {{1, false}, {2}});
        ASSERT_TRUE(out.close.empty());
        ASSERT_FALSE(out.declined || out.end_session);
    }
    // Answered "Cancel": the window is enabled again and stays.
    EXPECT_FALSE(step(quit, 600000, {{1}}).declined);
    EXPECT_TRUE(step(quit, 600000 + GuestQuit::kDeclineMs, {{1}}).declined);
}

TEST(GuestQuit, NativeMessageBoxCountsAsAPrompt) {
    GuestQuit quit;
    quit.begin(0, {{1}});
    (void)step(quit, 0, {{1}});
    EXPECT_FALSE(step(quit, 60000, {{1}}, false, true).declined);
    EXPECT_FALSE(step(quit, 120000, {}, false, true).end_session);
}

TEST(GuestQuit, DialogOpenAtQuitClosesBeforeItsDisabledOwner) {
    GuestQuit quit;
    quit.begin(0, {{1, false}, {2}});
    EXPECT_EQ(step(quit, 0, {{1, false}, {2}}).close, (Handles{2}));
    EXPECT_EQ(step(quit, 100, {{1}}).close, (Handles{1}));
}

TEST(GuestQuit, WindowlessProcessWaitsForItsPeersWindow) {
    GuestQuit quit;
    quit.begin(0, {});
    EXPECT_FALSE(step(quit, 60000, {}, true).end_session);
    EXPECT_FALSE(step(quit, 60100, {}).end_session);
    EXPECT_TRUE(step(quit, 60100 + GuestQuit::kWindowlessMs, {}).end_session);
}

TEST(GuestQuit, CancelStopsTheRequest) {
    GuestQuit quit;
    quit.begin(0, {});
    quit.cancel();
    EXPECT_FALSE(step(quit, 60000, {}).end_session);
}

}  // namespace
}  // namespace vitreo::windowing
