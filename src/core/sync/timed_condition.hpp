// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

#pragma once

/// @file timed_condition.hpp
/// @brief Condition variable whose timeouts end on time.
///
/// macOS lets a pthread condition wait, and a nanosleep, end late so that it
/// can group wake-ups: by a quarter of the interval up to about 4 ms for an
/// ordinary thread, and by 75 ms for one of QoS class UTILITY (measured on
/// macOS 26). A Windows timer is late by at most one tick, 1 ms under
/// timeBeginPeriod(1), and a program that sleeps 33 ms per frame runs at 27
/// instead of 30 frames per second. An address wait is late by a quarter of
/// the interval up to 2 ms in every class, so one that ends that much sooner
/// and then waits for the rest is late by less than 0.1 ms.
///
/// Same use as std::condition_variable: every wait may return early, and a
/// notifier changes the condition under the waiters' mutex.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <type_traits>
#include <utility>

#include <vitreo/wait_trace.hpp>

#if defined(__APPLE__)
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#endif

namespace vitreo {

/// Suspends until @p word no longer holds @p seen, a wake, or about @p timeout.
inline void timed_address_wait(std::atomic<std::uint32_t>& word, std::uint32_t seen,
                               std::chrono::nanoseconds timeout) noexcept {
    if (timeout.count() <= 0) return;
    diagnostics::wait_trace::Span span(diagnostics::wait_trace::Kind::Address,
                                       reinterpret_cast<std::uintptr_t>(&word));
#if defined(__APPLE__)
    (void)span.waited_with(::os_sync_wait_on_address_with_timeout(
        &word, seen, sizeof(seen), OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME,
        static_cast<std::uint64_t>(timeout.count())));
#else
    (void)word;
    (void)seen;
#endif
}

/// How long to wait when @p left remains: short of it by as much as the host
/// may add.
constexpr std::chrono::nanoseconds first_part_of_wait(std::chrono::nanoseconds left) noexcept {
    using namespace std::chrono_literals;
    if (left <= 250us) return left;
    return std::max<std::chrono::nanoseconds>(left * 4 / 5, left - 2100us);
}

/// Suspends the calling thread until @p deadline, never less, and about
/// 0.1 ms more.
inline void suspend_until(std::chrono::steady_clock::time_point deadline) noexcept {
    using namespace std::chrono_literals;
    std::atomic<std::uint32_t> nobody{0};
    namespace trace = ::vitreo::diagnostics::wait_trace;
    const trace::Reason why(trace::Kind::Sleep,
        static_cast<u64>(std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline - std::chrono::steady_clock::now()).count())));
    for (;;) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left <= 0ns) return;
        timed_address_wait(nobody, 0, first_part_of_wait(left));
    }
}

class TimedCondition {
public:
    TimedCondition() noexcept = default;
    TimedCondition(const TimedCondition&) = delete;
    TimedCondition& operator=(const TimedCondition&) = delete;

    void notify_one() noexcept { notify(false); }
    void notify_all() noexcept { notify(true); }

    void wait(std::unique_lock<std::mutex>& lock) { park(lock, std::chrono::hours(24)); }
    template <typename Ready>
    void wait(std::unique_lock<std::mutex>& lock, Ready ready) {
        while (!ready()) wait(lock);
    }

    template <typename Duration>
    std::cv_status wait_until(std::unique_lock<std::mutex>& lock,
                              const std::chrono::time_point<std::chrono::steady_clock, Duration>& deadline) {
        const auto left = deadline - std::chrono::steady_clock::now();
        if (left > left.zero()) {
            // Returns early, as any wait may; the caller then waits for the rest.
            park(lock, first_part_of_wait(std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::min<std::common_type_t<decltype(left), std::chrono::nanoseconds>>(
                               left, std::chrono::hours(24)))));
        }
        return std::chrono::steady_clock::now() >= deadline ? std::cv_status::timeout : std::cv_status::no_timeout;
    }
    template <typename Duration, typename Ready>
    bool wait_until(std::unique_lock<std::mutex>& lock,
                    const std::chrono::time_point<std::chrono::steady_clock, Duration>& deadline, Ready ready) {
        while (!ready()) {
            if (wait_until(lock, deadline) == std::cv_status::timeout) return ready();
        }
        return true;
    }
    template <typename Rep, typename Period, typename Ready>
    bool wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& timeout,
                  Ready ready) {
        return wait_until(lock, deadline_after(timeout), std::move(ready));
    }
    template <typename Rep, typename Period>
    std::cv_status wait_for(std::unique_lock<std::mutex>& lock, const std::chrono::duration<Rep, Period>& timeout) {
        return wait_until(lock, deadline_after(timeout));
    }

private:
    /// A Windows timeout reaches 49 days; a caller's max() is "for ever".
    template <typename Rep, typename Period>
    static std::chrono::steady_clock::time_point deadline_after(const std::chrono::duration<Rep, Period>& timeout) {
        constexpr auto kLongest = std::chrono::hours(24 * 365);
        const auto now = std::chrono::steady_clock::now();
        if (timeout > kLongest) return now + kLongest;
        return now + std::chrono::ceil<std::chrono::steady_clock::duration>(timeout);
    }

    void park(std::unique_lock<std::mutex>& lock, std::chrono::nanoseconds timeout) {
        // Announced before the last look at the sequence (which the kernel
        // takes), as a notifier advances the sequence before it looks for
        // waiters: one of the two sees the other.
        m_waiters.fetch_add(1, std::memory_order_seq_cst);
        const std::uint32_t seen = m_sequence.load(std::memory_order_seq_cst);
        lock.unlock();
        timed_address_wait(m_sequence, seen, timeout);
        m_waiters.fetch_sub(1, std::memory_order_seq_cst);
        lock.lock();
    }

    void notify(bool all) noexcept {
        m_sequence.fetch_add(1, std::memory_order_seq_cst);
        if (m_waiters.load(std::memory_order_seq_cst) == 0) return;
        if (diagnostics::wait_trace::on()) [[unlikely]] diagnostics::wait_trace::signalled(&m_sequence);
#if defined(__APPLE__)
        if (all) (void)::os_sync_wake_by_address_all(&m_sequence, sizeof(m_sequence), OS_SYNC_WAKE_BY_ADDRESS_NONE);
        else (void)::os_sync_wake_by_address_any(&m_sequence, sizeof(m_sequence), OS_SYNC_WAKE_BY_ADDRESS_NONE);
#else
        (void)all;
#endif
    }

    std::atomic<std::uint32_t> m_sequence{0};
    std::atomic<std::uint32_t> m_waiters{0};
};

}  // namespace vitreo
