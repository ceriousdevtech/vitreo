// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file striped_rwlock.hpp
/// @brief Reader/writer lock whose readers do not write to shared memory.
///
/// A lock with one reader count (spin_rwlock.hpp) makes every shared
/// acquisition and release write the same cache line. With eight threads each
/// taking it for well under a microsecond, millions of times a second, moving
/// that line between cores costs more than the work done under the lock. Here
/// each thread counts itself in one of kStripes lines, and only looks at a
/// flag that changes when a writer comes.
///
/// The price is paid by writers, which look at every stripe: use it where
/// shared acquisitions outnumber exclusive ones by far.
///
/// A waiting writer blocks new readers, so a stream of readers cannot starve
/// it. Not recursive, in either mode. A shared lock is released by the thread
/// that took it. Waiters spin briefly, then sleep on condition variables (not
/// std::atomic::wait: see spin_rwlock.hpp).
///
/// Satisfies the standard SharedMutex requirements.

#include "core/sync/spin_rwlock.hpp"

#include <vitreo/wait_trace.hpp>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace vitreo {

class StripedRwLock {
public:
    StripedRwLock() noexcept = default;
    StripedRwLock(const StripedRwLock&) = delete;
    StripedRwLock& operator=(const StripedRwLock&) = delete;

    void lock() noexcept {
        m_writers.lock();
        m_closed.store(1, std::memory_order_seq_cst);
        for (const auto& stripe : m_stripes) {
            if (stripe.readers.load(std::memory_order_seq_cst) != 0) wait_for_readers(stripe);
        }
    }
    bool try_lock() noexcept {
        if (!m_writers.try_lock()) return false;
        m_closed.store(1, std::memory_order_seq_cst);
        for (const auto& stripe : m_stripes) {
            if (stripe.readers.load(std::memory_order_seq_cst) != 0) {
                unlock();
                return false;
            }
        }
        return true;
    }
    void unlock() noexcept {
        m_closed.store(0, std::memory_order_seq_cst);
        if (m_sleeping_readers.load(std::memory_order_seq_cst) != 0) {
            std::lock_guard<std::mutex> g(m_sleep_mu);
            m_reader_cv.notify_all();
        }
        m_writers.unlock();
    }

    void lock_shared() noexcept {
        while (!try_lock_shared()) wait_until_open();
    }
    bool try_lock_shared() noexcept {
        auto& readers = m_stripes[stripe_of_this_thread()].readers;
        // Counted before the flag is read, and a writer sets the flag before
        // it reads the counts: at least one of the two sees the other.
        readers.fetch_add(1, std::memory_order_seq_cst);
        if (m_closed.load(std::memory_order_seq_cst) == 0) [[likely]] return true;
        leave(readers);
        return false;
    }
    void unlock_shared() noexcept { leave(m_stripes[stripe_of_this_thread()].readers); }

private:
    static constexpr std::uint32_t kStripes = 32;
    /// About 27 us of `isb` on an M4: longer than nearly every exclusive
    /// section (creating or destroying one object), and about what one sleep
    /// and wake-up costs. At 3 us, a Vulkan title's ten recording threads
    /// slept at each of them, a tenth of their time.
    static constexpr std::uint32_t kSpins = 1024;
    struct alignas(128) Stripe {
        std::atomic<std::uint32_t> readers{0};
    };

    static std::uint32_t stripe_of_this_thread() noexcept {
        static std::atomic<std::uint32_t> next{0};
        thread_local const std::uint32_t mine = next.fetch_add(1, std::memory_order_relaxed) % kStripes;
        return mine;
    }

    static void pause() noexcept {
#if defined(__aarch64__)
        __asm__ __volatile__("isb" ::: "memory");
#elif defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }

    void leave(std::atomic<std::uint32_t>& readers) noexcept {
        if (readers.fetch_sub(1, std::memory_order_seq_cst) != 1) return;
        if (m_closed.load(std::memory_order_seq_cst) == 0) [[likely]] return;
        if (m_writer_sleeping.load(std::memory_order_seq_cst) == 0) return;
        std::lock_guard<std::mutex> g(m_sleep_mu);
        m_writer_cv.notify_one();
    }

    // In both waits the sleeper announces itself and then reads the state,
    // and the other side changes the state and then reads the announcement,
    // all seq_cst: no wake-up is lost.
    void wait_for_readers(const Stripe& stripe) noexcept {
        const auto empty = [&] { return stripe.readers.load(std::memory_order_seq_cst) == 0; };
        for (std::uint32_t i = 0; i < kSpins; ++i) {
            if (empty()) return;
            pause();
        }
        std::unique_lock<std::mutex> g(m_sleep_mu);
        m_writer_sleeping.store(1, std::memory_order_seq_cst);
        m_writer_cv.wait(g, empty);
        m_writer_sleeping.store(0, std::memory_order_relaxed);
    }
    void wait_until_open() noexcept {
        const auto open = [&] { return m_closed.load(std::memory_order_seq_cst) == 0; };
        for (std::uint32_t i = 0; i < kSpins; ++i) {
            if (open()) return;
            pause();
        }
        std::unique_lock<std::mutex> g(m_sleep_mu);
        m_sleeping_readers.fetch_add(1, std::memory_order_seq_cst);
        // One wait, not a predicate loop: after a wake the caller tries again.
        if (!open()) m_reader_cv.wait(g);
        m_sleeping_readers.fetch_sub(1, std::memory_order_relaxed);
    }

    std::array<Stripe, kStripes> m_stripes;
    /// Set while a writer holds or waits for the lock. Read by every reader.
    alignas(128) std::atomic<std::uint32_t> m_closed{0};
    /// One writer at a time. Off the readers' line.
    alignas(128) SpinRwLock m_writers;
    std::atomic<std::uint32_t> m_sleeping_readers{0};
    std::atomic<std::uint32_t> m_writer_sleeping{0};
    std::mutex m_sleep_mu;
    diagnostics::wait_trace::Condition<std::condition_variable> m_reader_cv{diagnostics::wait_trace::Kind::HostLock};
    diagnostics::wait_trace::Condition<std::condition_variable> m_writer_cv{diagnostics::wait_trace::Kind::HostLock};
};

}  // namespace vitreo
