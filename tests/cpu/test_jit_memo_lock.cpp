// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "core/cpu/jit/jit_memo_lock.hpp"

using vitreo::cpu::jit::JitMemoLock;

namespace {

// Kernel-stress gate. With 32 threads on 14 cores, every unlock with sleepers
// is a ulock wake-all; ~25 threads in __ulock_wake/__ulock_wait on one
// address drove a kernel spinlock past its timeout and panicked macOS 25G332
// three times (Spinlock timeout
// @locks.c:798, panicked task vitreo_cpu_tests). These tests run only with
// VITREO_TEST_KERNEL_STRESS=1, on an otherwise idle machine.
bool kernel_stress_opted_in() {
    const char* v = std::getenv("VITREO_TEST_KERNEL_STRESS");
    return v != nullptr && std::strcmp(v, "1") == 0;
}

#define VITREO_REQUIRE_KERNEL_STRESS()                                       \
    do {                                                                     \
        if (!kernel_stress_opted_in())                                       \
            GTEST_SKIP() << "oversubscribed ulock wake storm; panicked the " \
                            "kernel (set VITREO_TEST_KERNEL_STRESS=1)";      \
    } while (0)

// Same exclusion check at low contention (fewer threads than cores, so the
// sleep path is rare): keeps default coverage without the wake storm.
TEST(JitMemoLock, ExcludesWritersFromReadersLowContention) {
    JitMemoLock lock;
    unsigned long long a = 0, b = 0;
    constexpr int kWriters = 2;
    constexpr int kReaders = 2;
    constexpr int kWrites = 20000;
    std::atomic<int> writers_done{0};
    std::atomic<unsigned long long> torn{0}, reads{0};
    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&] {
            for (int i = 0; i < kWrites; ++i) {
                std::unique_lock<JitMemoLock> g(lock);
                ++a;
                ++b;
            }
            writers_done.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&] {
            unsigned long long n = 0;
            while (writers_done.load(std::memory_order_acquire) < kWriters) {
                std::shared_lock<JitMemoLock> g(lock);
                if (a != b) torn.fetch_add(1, std::memory_order_relaxed);
                ++n;
            }
            reads.fetch_add(n, std::memory_order_relaxed);
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(torn.load(), 0u);
    EXPECT_EQ(a, static_cast<unsigned long long>(kWriters) * kWrites);
    EXPECT_EQ(b, a);
}

// Writers keep two plain counters equal; a reader that ever sees them differ
// overlapped a writer, and a final total short of the writes lost one to a
// writer/writer overlap. More threads than cores so holders get preempted
// and waiters reach the sleeping path.
TEST(JitMemoLock, ExcludesWritersFromReadersAndEachOther) {
    VITREO_REQUIRE_KERNEL_STRESS();
    JitMemoLock lock;
    unsigned long long a = 0, b = 0;
    constexpr int kWriters = 8;
    constexpr int kReaders = 24;
    constexpr int kWrites = 20000;
    std::atomic<bool> go{false};
    std::atomic<int> writers_done{0};
    std::atomic<unsigned long long> torn{0}, reads{0};
    std::vector<std::thread> threads;
    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int i = 0; i < kWrites; ++i) {
                std::unique_lock<JitMemoLock> g(lock);
                ++a;
                ++b;
            }
            writers_done.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    for (int r = 0; r < kReaders; ++r) {
        threads.emplace_back([&] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            unsigned long long n = 0;
            while (writers_done.load(std::memory_order_acquire) < kWriters) {
                std::shared_lock<JitMemoLock> g(lock);
                if (a != b) torn.fetch_add(1, std::memory_order_relaxed);
                ++n;
            }
            reads.fetch_add(n, std::memory_order_relaxed);
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& t : threads) t.join();
    EXPECT_EQ(torn.load(), 0u);
    EXPECT_EQ(a, static_cast<unsigned long long>(kWriters) * kWrites);
    EXPECT_EQ(b, a);
    EXPECT_GT(reads.load(), 0u);
}

// Readers that re-enter back to back never leave the lock free, so only the
// waiting-writer bit lets a writer in. The writer must finish while the
// readers are still running.
TEST(JitMemoLock, WaitingWriterIsNotStarvedByOverlappingReaders) {
    VITREO_REQUIRE_KERNEL_STRESS();
    JitMemoLock lock;
    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int r = 0; r < 8; ++r) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_acquire)) {
                std::shared_lock<JitMemoLock> g(lock);
                for (int spin = 0; spin < 64; ++spin) {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 2000; ++i) {
        std::unique_lock<JitMemoLock> g(lock);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();
    EXPECT_LT(elapsed, std::chrono::seconds(10));
}

TEST(JitMemoLock, TryLockRespectsHolders) {
    JitMemoLock lock;
    ASSERT_TRUE(lock.try_lock_shared());
    EXPECT_TRUE(lock.try_lock_shared()) << "readers share";
    EXPECT_FALSE(lock.try_lock()) << "a writer waits for readers";
    lock.unlock_shared();
    lock.unlock_shared();
    ASSERT_TRUE(lock.try_lock());
    EXPECT_FALSE(lock.try_lock());
    EXPECT_FALSE(lock.try_lock_shared());
    lock.unlock();
    EXPECT_TRUE(lock.try_lock_shared());
    lock.unlock_shared();
}


// ---- Sleep/wake path at low contention (a handful of threads, never more
// than cores). Each test parks waiters past the spin budget (tens of ms vs
// ~130 pauses) so they really sleep, then checks who gets woken.

// Waits for @p cond up to 10 s; aborts the process on timeout so a lost
// wake-up fails the run instead of hanging it.
template <class F>
void await_or_abort(F cond, const char* what) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!cond()) {
        if (std::chrono::steady_clock::now() > deadline) {
            std::fprintf(stderr, "JitMemoLock: timed out waiting for %s (lost wake-up?)\n", what);
            std::fflush(stderr);
            std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
void park_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

TEST(JitMemoLockWake, SleepingWriterWokenByLastReader) {
    JitMemoLock lock;
    lock.lock_shared();
    lock.lock_shared();
    std::atomic<bool> got{false};
    std::thread w([&] {
        lock.lock();
        got.store(true);
        lock.unlock();
    });
    park_ms(40);
    EXPECT_FALSE(got.load());
    lock.unlock_shared();
    park_ms(20);
    EXPECT_FALSE(got.load()) << "one reader still holds it";
    lock.unlock_shared();
    await_or_abort([&] { return got.load(); }, "writer after last reader");
    w.join();
}

TEST(JitMemoLockWake, SleepingWriterBlocksNewReaders) {
    JitMemoLock lock;
    lock.lock_shared();
    std::atomic<bool> got{false}, release{false};
    std::thread w([&] {
        lock.lock();
        got.store(true);
        while (!release.load()) park_ms(1);
        lock.unlock();
    });
    park_ms(40);
    EXPECT_FALSE(lock.try_lock_shared()) << "a waiting writer must block new readers";
    lock.unlock_shared();
    await_or_abort([&] { return got.load(); }, "writer");
    EXPECT_FALSE(lock.try_lock_shared());
    release.store(true);
    w.join();
    EXPECT_TRUE(lock.try_lock_shared());
    lock.unlock_shared();
}

TEST(JitMemoLockWake, AllSleepingWritersEventuallyRun) {
    JitMemoLock lock;
    lock.lock();
    constexpr int kWriters = 3;
    std::atomic<int> done{0};
    int inside = 0, max_inside = 0;
    std::vector<std::thread> ws;
    for (int i = 0; i < kWriters; ++i) {
        ws.emplace_back([&] {
            lock.lock();
            ++inside;
            if (inside > max_inside) max_inside = inside;
            park_ms(5);  // let the others re-park behind us
            --inside;
            lock.unlock();
            done.fetch_add(1);
        });
    }
    park_ms(40);
    EXPECT_EQ(done.load(), 0);
    lock.unlock();
    await_or_abort([&] { return done.load() == kWriters; }, "every writer (wake-one chain)");
    for (auto& t : ws) t.join();
    EXPECT_EQ(max_inside, 1);
}

TEST(JitMemoLockWake, SleepingReadersAllWokenAndShare) {
    JitMemoLock lock;
    lock.lock();
    constexpr int kReaders = 3;
    std::atomic<int> holding{0}, peak{0}, done{0};
    std::vector<std::thread> rs;
    for (int i = 0; i < kReaders; ++i) {
        rs.emplace_back([&] {
            lock.lock_shared();
            const int h = holding.fetch_add(1) + 1;
            int p = peak.load();
            while (h > p && !peak.compare_exchange_weak(p, h)) {}
            // Hold until every reader is inside: proves they share it.
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (peak.load() < kReaders && std::chrono::steady_clock::now() < until) park_ms(1);
            holding.fetch_sub(1);
            lock.unlock_shared();
            done.fetch_add(1);
        });
    }
    park_ms(40);
    EXPECT_EQ(holding.load(), 0);
    lock.unlock();
    await_or_abort([&] { return done.load() == kReaders; }, "every reader after writer unlock");
    for (auto& t : rs) t.join();
    EXPECT_EQ(peak.load(), kReaders);
}

TEST(JitMemoLockWake, MixedSleepersWriterFirstThenReaders) {
    JitMemoLock lock;
    lock.lock();
    std::atomic<int> order{0}, writer_at{-1}, readers_done{0};
    std::thread w([&] {
        lock.lock();
        writer_at.store(order.fetch_add(1));
        park_ms(5);
        lock.unlock();
    });
    park_ms(30);  // writer parked first (sets kWriterWaiting)
    std::vector<std::thread> rs;
    for (int i = 0; i < 2; ++i) {
        rs.emplace_back([&] {
            lock.lock_shared();
            order.fetch_add(1);
            lock.unlock_shared();
            readers_done.fetch_add(1);
        });
    }
    park_ms(30);
    lock.unlock();
    await_or_abort([&] { return readers_done.load() == 2 && writer_at.load() >= 0; }, "mixed sleepers");
    w.join();
    for (auto& t : rs) t.join();
    EXPECT_EQ(writer_at.load(), 0) << "the waiting writer goes before readers that queued behind it";
}

TEST(JitMemoLockWake, WriterNotStarvedByTwoOverlappingReaders) {
    JitMemoLock lock;
    std::atomic<bool> stop{false};
    std::vector<std::thread> rs;
    for (int i = 0; i < 2; ++i) {
        rs.emplace_back([&] {
            while (!stop.load()) {
                std::shared_lock<JitMemoLock> g(lock);
                park_ms(1);
            }
        });
    }
    park_ms(10);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 50; ++i) {
        std::unique_lock<JitMemoLock> g(lock);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stop.store(true);
    for (auto& t : rs) t.join();
    EXPECT_LT(elapsed, std::chrono::seconds(5));
}

}  // namespace
