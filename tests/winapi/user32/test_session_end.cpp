// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_session_end.cpp
/// @brief The end-session sequence. Order, parameters and who may decline are
///        from Learn "WM_QUERYENDSESSION", "WM_ENDSESSION", "Guidelines for
///        Applications" and "Shutdown Changes for Windows Vista".

#include "winapi/user32/messages/session_end.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <tuple>

namespace vitreo::winapi {
namespace {

using namespace std::chrono_literals;
using Sent = std::tuple<u32, u32, u64, u64>;  // hwnd, message, wParam, lParam

struct FakeProcess {
    std::vector<u32> windows{1, 2};
    std::mutex mutex;
    std::vector<Sent> sent;
    std::vector<std::pair<u32, u32>> posted;
    std::function<std::optional<u64>(u32, u32, u64)> answer =
        [](u32, u32 message, u64) { return message == 0x0011 ? 1u : 0u; };
    std::atomic<bool> visible{false};
    std::atomic<bool> exiting{false};
    std::atomic<int> terminated{0};
    std::atomic<int> killed{0};
    SessionEnd end;

    FakeProcess() {
        end.set_timing({.answer = 50ms, .close = 100ms, .exit = 250ms, .exiting = 600ms, .kill = 100ms});
        end.set_host({
            .top_level_windows = [this] { return windows; },
            .send = [this](u32 hwnd, u32 message, u64 wparam, u64 lparam, u32) {
                {
                    std::lock_guard lock(mutex);
                    sent.emplace_back(hwnd, message, wparam, lparam);
                }
                return answer(hwnd, message, wparam);
            },
            .post = [this](u32 hwnd, u32 message) {
                std::lock_guard lock(mutex);
                posted.emplace_back(hwnd, message);
            },
            .has_visible_window = [this] { return visible.load(); },
            .exiting = [this] { return exiting.load(); },
            .terminate = [this] { ++terminated; },
            .kill = [this] { ++killed; },
        });
    }
    std::vector<Sent> messages() {
        std::lock_guard lock(mutex);
        return sent;
    }
    bool wait(const std::function<bool()>& done, std::chrono::milliseconds limit = 3s) {
        const auto until = std::chrono::steady_clock::now() + limit;
        while (!done() && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(5ms);
        return done();
    }
};

TEST(SessionEndTest, AsksEveryWindowThenEndsClosesAndTerminates) {
    FakeProcess process;
    process.end.start();
    ASSERT_TRUE(process.wait([&] { return process.killed == 1; }));
    EXPECT_EQ(process.messages(), (std::vector<Sent>{{1, 0x0011, 0, 1}, {2, 0x0011, 0, 1},
                                                     {1, 0x0016, 1, 1}, {2, 0x0016, 1, 1}}));
    EXPECT_EQ(process.posted, (std::vector<std::pair<u32, u32>>{{1, 0x0010}, {2, 0x0010}}));
    EXPECT_EQ(process.terminated, 1);
}

TEST(SessionEndTest, VisibleApplicationMayDecline) {
    FakeProcess process;
    process.answer = [](u32, u32, u64) { return 0u; };
    process.visible = true;
    process.end.start();
    // The system stops asking at the first zero, and tells those it asked.
    ASSERT_TRUE(process.wait([&] { return process.messages().size() == 2; }));
    std::this_thread::sleep_for(400ms);
    EXPECT_EQ(process.messages(), (std::vector<Sent>{{1, 0x0011, 0, 1}, {1, 0x0016, 0, 1}}));
    EXPECT_EQ(process.terminated, 0);
    // The next quit asks again.
    process.end.start();
    EXPECT_TRUE(process.wait([&] { return process.messages().size() == 4; }));
}

TEST(SessionEndTest, ApplicationWithoutAVisibleWindowCannotDecline) {
    FakeProcess process;
    process.answer = [](u32, u32, u64) { return 0u; };
    process.end.start();
    EXPECT_TRUE(process.wait([&] { return process.terminated == 1; }));
}

TEST(SessionEndTest, WindowThatDoesNotAnswerDoesNotHoldItUp) {
    FakeProcess process;
    process.answer = [](u32, u32, u64) { return std::nullopt; };
    process.end.start();
    EXPECT_TRUE(process.wait([&] { return process.terminated == 1; }));
}

TEST(SessionEndTest, ExitingProcessGetsLongerAndIsNotTerminatedWhenItFinishes) {
    FakeProcess process;
    process.exiting = true;
    process.end.start();
    std::this_thread::sleep_for(400ms);  // past .exit, within .exiting
    EXPECT_EQ(process.terminated, 0);
    process.end.stop();
    EXPECT_EQ(process.terminated, 0);
    EXPECT_TRUE(process.posted.empty());
}

}  // namespace
}  // namespace vitreo::winapi
