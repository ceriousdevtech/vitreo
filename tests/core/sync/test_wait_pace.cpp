// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// WaitPace and watch_word: how long a wait looks before it sleeps

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "core/sync/wait_pace.hpp"

using vitreo::ThreadWaitPaces;
using vitreo::WaitPace;

namespace {
constexpr std::uint32_t us(double n) {
    return static_cast<std::uint32_t>(n * WaitPace::kTicksPerMicrosecond);
}
void note(WaitPace& pace, double microseconds, int times) {
    for (int i = 0; i < times; ++i) pace.note(us(microseconds));
}
}  // namespace

TEST(WaitPace, AnUnknownWaitSleepsAtOnce) { EXPECT_EQ(WaitPace{}.watch_ticks(), 0u); }

TEST(WaitPace, ShortWaitsAreWatchedAsLongAsTheyLast) {
    WaitPace one, three, ten;
    note(one, 1, 16);
    note(three, 3, 16);
    note(ten, 10, 16);
    EXPECT_EQ(one.watch_ticks(), us(2));
    EXPECT_EQ(three.watch_ticks(), us(4));
    EXPECT_EQ(ten.watch_ticks(), us(16));
}

TEST(WaitPace, LongWaitsAreNotWatched) {
    WaitPace pace;
    note(pace, 200, 64);
    EXPECT_EQ(pace.watch_ticks(), 0u);
    note(pace, 40, 256);
    EXPECT_EQ(pace.watch_ticks(), 0u);
    pace.note(~std::uint64_t{0});
    EXPECT_EQ(pace.watch_ticks(), 0u);
}

// Watching pays only while what it saves outweighs what the long waits lose.
TEST(WaitPace, AMixIsDecidedByItsShares) {
    const auto choice = [](int short_ones, int long_ones) {
        WaitPace pace;
        for (int round = 0; round < 8; ++round) {
            note(pace, 1.5, short_ones);
            note(pace, 500, long_ones);
        }
        return pace.watch_ticks();
    };
    EXPECT_EQ(choice(4, 4), us(2));
    EXPECT_EQ(choice(0, 8), 0u);
    // One wait in sixteen short: 15 x 2 us lost for 1 x 24 us.
    WaitPace rare;
    for (int round = 0; round < 8; ++round) {
        note(rare, 1.5, 1);
        note(rare, 500, 15);
    }
    EXPECT_EQ(rare.watch_ticks(), 0u);
}

TEST(WaitPace, FollowsAChange) {
    WaitPace pace;
    note(pace, 1, 500);
    EXPECT_EQ(pace.watch_ticks(), us(2));
    note(pace, 1000, 400);
    EXPECT_EQ(pace.watch_ticks(), 0u);
    note(pace, 1, 100);
    EXPECT_EQ(pace.watch_ticks(), us(2));
}

TEST(WaitPace, EachObjectHasItsOwn) {
    ThreadWaitPaces paces;
    note(paces.of(5), 1, 16);
    note(paces.of(6), 1000, 16);
    EXPECT_EQ(paces.of(5).watch_ticks(), us(2));
    EXPECT_EQ(paces.of(6).watch_ticks(), 0u);
    // Same slot, another object: starts anew.
    EXPECT_EQ(paces.of(5 + 16).watch_ticks(), 0u);
    EXPECT_EQ(paces.of(5).watch_ticks(), 0u);
}

TEST(WatchWord, ReturnsWhatItSees) {
    std::atomic<std::uint32_t> word{3};
    EXPECT_EQ(vitreo::watch_word(word, 0, us(1000)), 3u) << "already different";
    EXPECT_EQ(vitreo::watch_word(word, 3, 0), 3u) << "one look";
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(vitreo::watch_word(word, 3, us(200)), 3u);
#if defined(__APPLE__) && defined(__aarch64__)
    EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::microseconds(199));
#else
    (void)start;
#endif
}

#if defined(__APPLE__) && defined(__aarch64__)
TEST(WatchWord, SeesAnotherThreadsStore) {
    std::atomic<std::uint32_t> word{0};
    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        word.store(7, std::memory_order_release);
    });
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(vitreo::watch_word(word, 0, std::uint64_t{us(20'000'000)}), 7u);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
    writer.join();
}
#endif
