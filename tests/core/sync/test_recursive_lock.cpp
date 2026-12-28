// SPDX-License-Identifier: LGPL-2.1-only
#include "core/sync/recursive_lock.hpp"

#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <vitreo/common.hpp>

namespace vitreo {
namespace {

bool free_for_another_thread(RecursiveLock& lock) {
    bool taken = false;
    std::thread([&] {
        taken = lock.try_lock();
        if (taken) lock.unlock();
    }).join();
    return taken;
}

TEST(RecursiveLockTest, IsFreeOnlyOnceEveryLevelIsGivenBack) {
    RecursiveLock lock;
    EXPECT_TRUE(free_for_another_thread(lock));
    lock.lock();
    EXPECT_TRUE(lock.try_lock());
    {
        const std::lock_guard<RecursiveLock> third(lock);
        EXPECT_FALSE(free_for_another_thread(lock));
    }
    lock.unlock();
    EXPECT_FALSE(free_for_another_thread(lock));
    lock.unlock();
    EXPECT_TRUE(free_for_another_thread(lock));
}

TEST(RecursiveLockTest, OneThreadAtATimeIsInside) {
    RecursiveLock lock;
    u64 count = 0;
    constexpr u64 kThreads = 6, kRounds = 40'000;
    std::vector<std::thread> threads;
    for (u64 t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (u64 i = 0; i < kRounds; ++i) {
                std::unique_lock<RecursiveLock> outer(lock, std::defer_lock);
                if ((i + t) % 3 != 0 || !outer.try_lock()) outer.lock();
                const std::lock_guard<RecursiveLock> inner(lock);
                ++count;
            }
        });
    }
    for (std::thread& thread : threads) thread.join();
    EXPECT_EQ(count, kThreads * kRounds);
}

}  // namespace
}  // namespace vitreo
