// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file spin_rwlock.hpp
/// @brief Spin-then-sleep reader/writer lock for short, hot critical sections.
///
/// Darwin's pthread_rwlock hands a contended lock off through the kernel on
/// every unlock. Under the compile memo's access pattern (every dispatch miss
/// and every compile reads it, every fresh emit writes it, each for well under
/// a microsecond) produces a pure handoff convoy in a 70-thread browser
/// process: ~11 threads parked in _pthread_rwlock_lock_slow at 11% CPU with
/// nobody holding the lock for long. This lock keeps the uncontended paths to
/// one atomic RMW, spins briefly when contended (critical sections are
/// shorter than a sleep/wake round trip), and only then sleeps.
///
/// A waiting writer blocks new readers, so a stream of readers cannot starve
/// a writer.
///
/// Sleeping (after the spin budget) uses a mutex and two condition variables, not
/// std::atomic::wait: on Darwin that is __ulock_wait/__ulock_wake on the state word, and the old
/// notify_all-on-every-contended-unlock drove an oversubscribed wake-all storm into the kernel's
/// ulock bucket spinlock until it timed out and panicked macOS three times. Now an unlock wakes at
/// most one sleeping writer, and wakes the sleeping readers only when they can all actually proceed
/// (no writer holds or waits for the lock). Not recursive: a thread holding it shared must not take
/// it again while a writer may be waiting.
///
/// Satisfies the standard SharedMutex requirements, so std::shared_lock,
/// std::unique_lock and std::lock_guard work unchanged.

#include <vitreo/wait_trace.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace vitreo {

class SpinRwLock {
public:
    SpinRwLock() noexcept = default;
    SpinRwLock(const SpinRwLock&) = delete;
    SpinRwLock& operator=(const SpinRwLock&) = delete;

    void lock() noexcept {
        std::uint32_t expected = 0;
        if (m_state.compare_exchange_strong(expected, kWriter,
                                            std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
            return;
        }
        lock_slow();
    }
    bool try_lock() noexcept {
        std::uint32_t s = m_state.load(std::memory_order_relaxed);
        while ((s & (kWriter | kReaderMask)) == 0) {
            // Taking it clears kWriterWaiting; any other waiting writer sets
            // it again on its next pass.
            if (m_state.compare_exchange_weak(s, kWriter,
                                              std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }
    void unlock() noexcept {
        // Keep kWriterWaiting: another writer may have queued behind us.
        const std::uint32_t now =
            m_state.fetch_and(~kWriter, std::memory_order_seq_cst) & ~kWriter;
        wake_after_unlock(now);
    }

    void lock_shared() noexcept {
        if (try_lock_shared()) return;
        lock_shared_slow();
    }
    bool try_lock_shared() noexcept {
        std::uint32_t s = m_state.load(std::memory_order_relaxed);
        while ((s & (kWriter | kWriterWaiting)) == 0) {
            if (m_state.compare_exchange_weak(s, s + 1,
                                              std::memory_order_acquire,
                                              std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }
    void unlock_shared() noexcept {
        const std::uint32_t prev =
            m_state.fetch_sub(1, std::memory_order_seq_cst);
        // Only a writer waits for readers, and only for the count to reach 0.
        if ((prev & kReaderMask) == 1) wake_after_unlock(prev - 1);
    }

private:
    static constexpr std::uint32_t kWriter = 1u << 31;
    static constexpr std::uint32_t kWriterWaiting = 1u << 30;
    static constexpr std::uint32_t kReaderMask = kWriterWaiting - 1;
    // About 130 pause instructions before sleeping: on the order of a memo
    // critical section, far shorter than a sleep/wake round trip.
    static constexpr std::uint32_t kSpinRounds = 8;

    static void pause(std::uint32_t round) noexcept {
        const std::uint32_t n = 1u << (round < 5 ? round : 5);
        for (std::uint32_t i = 0; i < n; ++i) {
#if defined(__aarch64__)
            __asm__ __volatile__("isb" ::: "memory");
#elif defined(__x86_64__)
            __builtin_ia32_pause();
#endif
        }
    }

    // m_sleepers: sleeping writers in the low half, sleeping readers in the
    // high half. Changed only under m_sleep_mu; read lock-free by unlockers.
    static constexpr std::uint32_t kSleepWriter = 1;
    static constexpr std::uint32_t kSleepReader = 1u << 16;
    static constexpr std::uint32_t kSleepWriterMask = kSleepReader - 1;

    static bool writer_blocked(std::uint32_t s) noexcept {
        return (s & (kWriter | kReaderMask)) != 0;
    }
    static bool reader_blocked(std::uint32_t s) noexcept {
        return (s & (kWriter | kWriterWaiting)) != 0;
    }

    /// Sleep once while the lock is still unavailable to this kind of waiter.
    /// The sleeper count and the state are both seq_cst, and both the
    /// sleeper's check-then-wait and the waker's notify happen under
    /// m_sleep_mu, so either the unlocker sees the sleeper (and notifies after
    /// it is waiting) or the sleeper sees the released state. Returns after
    /// any wake (including spurious); the caller re-runs its acquire loop.
    void sleep_writer() noexcept {
        std::unique_lock<std::mutex> g(m_sleep_mu);
        m_sleepers.fetch_add(kSleepWriter, std::memory_order_seq_cst);
        const std::uint32_t s = m_state.load(std::memory_order_seq_cst);
        // Keep kWriterWaiting asserted while asleep (an acquiring writer
        // clears it) so a reader stream cannot keep a sleeping writer out.
        if (writer_blocked(s) && (s & kWriterWaiting) != 0) {
            m_writer_cv.wait(g);
        }
        m_sleepers.fetch_sub(kSleepWriter, std::memory_order_relaxed);
    }
    void sleep_reader() noexcept {
        std::unique_lock<std::mutex> g(m_sleep_mu);
        m_sleepers.fetch_add(kSleepReader, std::memory_order_seq_cst);
        if (reader_blocked(m_state.load(std::memory_order_seq_cst))) {
            m_reader_cv.wait(g);
        }
        m_sleepers.fetch_sub(kSleepReader, std::memory_order_relaxed);
    }

    /// Called after an unlock left the state at @p now. Wakes one sleeping
    /// writer if a writer could now take the lock, and every sleeping reader
    /// if readers could (they all can share it). A woken writer that loses the
    /// race goes back to sleep behind whoever won; that holder's unlock wakes
    /// the next one, so no sleeping writer is stranded.
    void wake_after_unlock(std::uint32_t now) noexcept {
        const std::uint32_t sl = m_sleepers.load(std::memory_order_seq_cst);
        if (sl == 0) return;
        const bool wake_writer =
            (sl & kSleepWriterMask) != 0 && !writer_blocked(now);
        const bool wake_readers =
            (sl & ~kSleepWriterMask) != 0 && !reader_blocked(now);
        if (!wake_writer && !wake_readers) return;
        std::lock_guard<std::mutex> g(m_sleep_mu);
        if (wake_writer) m_writer_cv.notify_one();
        if (wake_readers) m_reader_cv.notify_all();
    }

    void lock_slow() noexcept {
        std::uint32_t round = 0;
        for (;;) {
            std::uint32_t s = m_state.load(std::memory_order_relaxed);
            if ((s & (kWriter | kReaderMask)) == 0) {
                if (m_state.compare_exchange_weak(s, kWriter,
                                                  std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    return;
                }
                continue;
            }
            if ((s & kWriterWaiting) == 0) {
                m_state.fetch_or(kWriterWaiting, std::memory_order_relaxed);
                continue;
            }
            if (round < kSpinRounds) {
                pause(round++);
                continue;
            }
            sleep_writer();
            round = 0;
        }
    }

    void lock_shared_slow() noexcept {
        std::uint32_t round = 0;
        for (;;) {
            std::uint32_t s = m_state.load(std::memory_order_relaxed);
            if ((s & (kWriter | kWriterWaiting)) == 0) {
                if (m_state.compare_exchange_weak(s, s + 1,
                                                  std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
                    return;
                }
                continue;
            }
            if (round < kSpinRounds) {
                pause(round++);
                continue;
            }
            sleep_reader();
            round = 0;
        }
    }

    std::atomic<std::uint32_t> m_state{0};
    std::atomic<std::uint32_t> m_sleepers{0};
    std::mutex m_sleep_mu;
    diagnostics::wait_trace::Condition<std::condition_variable> m_writer_cv{diagnostics::wait_trace::Kind::HostLock};
    diagnostics::wait_trace::Condition<std::condition_variable> m_reader_cv{diagnostics::wait_trace::Kind::HostLock};
};

}  // namespace vitreo
