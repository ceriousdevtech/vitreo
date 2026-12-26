// SPDX-License-Identifier: LGPL-2.1-only
#include "core/sync/striped_rwlock.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace vitreo {
namespace {

using namespace std::chrono_literals;

TEST(StripedRwLockTest, ReadersShareAndAWriterIsAlone) {
    StripedRwLock lock;
    lock.lock_shared();
    std::thread([&] {
        EXPECT_TRUE(lock.try_lock_shared());
        lock.unlock_shared();
        EXPECT_FALSE(lock.try_lock());
        // The refused writer left the lock open.
        EXPECT_TRUE(lock.try_lock_shared());
        lock.unlock_shared();
    }).join();
    lock.unlock_shared();
    ASSERT_TRUE(lock.try_lock());
    std::thread([&] {
        EXPECT_FALSE(lock.try_lock_shared());
        EXPECT_FALSE(lock.try_lock());
    }).join();
    lock.unlock();
    lock.lock_shared();
    lock.unlock_shared();
}

TEST(StripedRwLockTest, AWaitingWriterStopsNewReadersAndThenGetsTheLock) {
    StripedRwLock lock;
    lock.lock_shared();
    std::atomic<bool> wrote{false};
    std::thread writer([&] {
        std::lock_guard hold(lock);
        wrote = true;
    });
    // Long enough for the writer, and then the reader, to be asleep.
    while (lock.try_lock_shared()) {
        lock.unlock_shared();
        std::this_thread::yield();
    }
    std::atomic<bool> read{false};
    std::thread reader([&] {
        std::shared_lock hold(lock);
        read = true;
    });
    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(wrote);
    EXPECT_FALSE(read);
    lock.unlock_shared();
    writer.join();
    reader.join();
    EXPECT_TRUE(wrote);
    EXPECT_TRUE(read);
}

// More threads than stripes, so some share one. A lost wake-up hangs here; a
// broken exclusion tears the pair of plain counters.
TEST(StripedRwLockTest, ManyReadersAndWritersNeitherOverlapNorSleepForever) {
    StripedRwLock lock;
    std::uint64_t a = 0, b = 0;
    std::atomic<int> torn{0};
    std::vector<std::thread> threads;
    constexpr int kThreads = 40, kRounds = 3000;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kRounds; ++i) {
                if ((i + t) % 16 == 0) {
                    std::lock_guard hold(lock);
                    ++a;
                    ++b;
                } else {
                    std::shared_lock hold(lock);
                    if (a != b) ++torn;
                }
            }
        });
    }
    for (auto& thread : threads) thread.join();
    EXPECT_EQ(torn, 0);
    EXPECT_EQ(a, b);
    EXPECT_GE(a, std::uint64_t{kThreads} * (kRounds / 16));
}

TEST(StripedRwLockTest, WorksWithAConditionVariable) {
    StripedRwLock lock;
    std::condition_variable_any changed;
    int turn = 0;
    std::thread other([&] {
        std::unique_lock hold(lock);
        for (int i = 0; i < 2000; ++i) {
            changed.wait(hold, [&] { return turn % 2 == 1; });
            ++turn;
            changed.notify_all();
        }
    });
    {
        std::unique_lock hold(lock);
        for (int i = 0; i < 2000; ++i) {
            ++turn;
            changed.notify_all();
            changed.wait(hold, [&] { return turn % 2 == 0; });
        }
    }
    other.join();
    EXPECT_EQ(turn, 4000);
}

}  // namespace
}  // namespace vitreo
