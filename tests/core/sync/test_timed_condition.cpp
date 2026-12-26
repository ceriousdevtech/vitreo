// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// TimedCondition and suspend_until: timeouts that end on time

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "core/sync/timed_condition.hpp"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

/// The median of nine waits: one descheduled thread does not decide the test.
template <typename Wait>
std::chrono::nanoseconds median_lateness(std::chrono::nanoseconds interval, Wait wait) {
    std::array<std::chrono::nanoseconds, 9> late{};
    for (auto& l : late) {
        const auto deadline = Clock::now() + interval;
        wait(deadline);
        l = Clock::now() - deadline;
        EXPECT_GE(l, 0ns) << "a timeout ended before its deadline";
    }
    std::nth_element(late.begin(), late.begin() + 4, late.end());
    return late[4];
}

}  // namespace

TEST(TimedCondition, TimeoutsEndWithinAWindowsTick) {
    vitreo::TimedCondition condition;
    std::mutex mutex;
    for (const auto interval : {1ms, 5ms, 33ms}) {
        EXPECT_LE(median_lateness(interval, [&](Clock::time_point deadline) {
            std::unique_lock lock(mutex);
            EXPECT_FALSE(condition.wait_until(lock, deadline, [] { return false; }));
        }), 1ms) << interval.count() << " ms";
    }
}

TEST(TimedCondition, SuspendUntilNeverEndsEarlyAndEndsWithinATick) {
    for (const auto interval : {1ms, 5ms, 33ms}) {
        EXPECT_LE(median_lateness(interval, [](Clock::time_point deadline) {
            vitreo::suspend_until(deadline);
        }), 1ms) << interval.count() << " ms";
    }
    vitreo::suspend_until(Clock::now() - 1s);  // the past: returns at once
}

TEST(TimedCondition, NotifyEndsAWaitLongBeforeItsTimeout) {
    vitreo::TimedCondition condition;
    std::mutex mutex;
    bool ready = false;
    const auto start = Clock::now();
    std::thread notifier([&] {
        std::this_thread::sleep_for(10ms);
        { std::lock_guard lock(mutex); ready = true; }
        condition.notify_one();
    });
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(condition.wait_for(lock, 30s, [&] { return ready; }));
        EXPECT_TRUE(lock.owns_lock());
    }
    notifier.join();
    EXPECT_LT(Clock::now() - start, 10s);
}

TEST(TimedCondition, HugeTimeoutsDoNotOverflow) {
    vitreo::TimedCondition condition;
    std::mutex mutex;
    bool ready = false;
    std::thread notifier([&] {
        std::this_thread::sleep_for(5ms);
        { std::lock_guard lock(mutex); ready = true; }
        condition.notify_all();
    });
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(condition.wait_for(lock, std::chrono::milliseconds::max(), [&] { return ready; }));
    }
    notifier.join();
    std::unique_lock lock(mutex);
    EXPECT_TRUE(condition.wait_until(lock, Clock::time_point::max(), [&] { return ready; }));
}

// Hand-offs between waiters and notifiers under the mutex; a lost wake would
// leave a waiter parked until the 30 s timeout.
TEST(TimedCondition, NoWakeIsLost) {
    vitreo::TimedCondition produced, consumed;
    std::mutex mutex;
    int items = 0, taken = 0;
    bool timed_out = false;
    constexpr int kThreads = 4, kEach = 5000;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kEach; ++i) {
                std::unique_lock lock(mutex);
                if (!consumed.wait_for(lock, 30s, [&] { return items < 2; })) timed_out = true;
                ++items;
                lock.unlock();
                produced.notify_one();
            }
        });
        threads.emplace_back([&] {
            for (int i = 0; i < kEach; ++i) {
                std::unique_lock lock(mutex);
                if (!produced.wait_for(lock, 30s, [&] { return items > 0; })) timed_out = true;
                --items;
                ++taken;
                lock.unlock();
                consumed.notify_one();
            }
        });
    }
    for (std::thread& t : threads) t.join();
    EXPECT_FALSE(timed_out);
    EXPECT_EQ(taken, kThreads * kEach);
    EXPECT_EQ(items, 0);
}

TEST(TimedCondition, NotifyAllReleasesEveryWaiter) {
    vitreo::TimedCondition condition;
    std::mutex mutex;
    bool go = false;
    std::atomic<int> released{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            std::unique_lock lock(mutex);
            if (condition.wait_for(lock, 30s, [&] { return go; })) released.fetch_add(1);
        });
    }
    std::this_thread::sleep_for(20ms);
    { std::lock_guard lock(mutex); go = true; }
    condition.notify_all();
    for (std::thread& t : threads) t.join();
    EXPECT_EQ(released.load(), 8);
}
