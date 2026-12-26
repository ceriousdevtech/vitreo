// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64

/// @file wait_pace.hpp
/// @brief How long a wait watches its word before the thread sleeps.
///
/// Measured on an M4 Pro: putting a thread to sleep on an address and waking
/// it again costs about 3 us of CPU on each side, and the woken thread runs
/// 5 us later at best, 60-90 us later in one case of ten, and a millisecond
/// later in one of a hundred. A word that is watched is seen to change within
/// 0.3 us, and the signaller makes no system call. So a wait that ends within
/// a few microseconds, as those of a job system's workers often do, is better
/// watched; one that lasts longer should give its core away at once.
///
/// Which kind a wait is depends on the thread and the object, and it is
/// learned: WaitPace keeps how long the recent waits of one thread on one
/// object lasted and derives the time worth watching.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

namespace vitreo {

/// Clock of WaitPace: 24 MHz on every Apple core. 0 where words are not
/// watched.
inline std::uint64_t wait_ticks_now() noexcept {
#if defined(__APPLE__) && defined(__aarch64__)
    return mach_absolute_time();
#else
    return 0;
#endif
}

class WaitPace {
public:
    static constexpr std::uint32_t kTicksPerMicrosecond = 24;
    /// The choices: 2, 4, 8 and 16 us (or not at all).
    static constexpr std::array<std::uint32_t, 4> kWatchTicks{
        2 * kTicksPerMicrosecond, 4 * kTicksPerMicrosecond, 8 * kTicksPerMicrosecond,
        16 * kTicksPerMicrosecond};
    /// What a sleep costs, as the watching time it is worth: the CPU of both
    /// sides (about 6 us), the later start of the woken thread, and its cold
    /// caches.
    static constexpr std::uint32_t kSleepTicks = 24 * kTicksPerMicrosecond;

    /// A wait lasted @p ticks from its start to its release.
    void note(std::uint64_t ticks) noexcept {
        std::size_t bin = 0;
        while (bin < kWatchTicks.size() && ticks > kWatchTicks[bin]) ++bin;
        ++m_count[bin];
        if (++m_total >= kForget) {
            // Old waits fade: half their weight goes every kForget / 2 waits.
            m_total = 0;
            for (std::uint8_t& n : m_count) {
                n = static_cast<std::uint8_t>(n / 2);
                m_total = static_cast<std::uint8_t>(m_total + n);
            }
        }
        if ((++m_since_choice & 7u) == 0) choose();
    }

    /// Ticks to watch before sleeping; 0 = sleep at once.
    [[nodiscard]] std::uint32_t watch_ticks() const noexcept { return m_watch; }
    /// Enough waits were seen for watch_ticks() to mean something.
    [[nodiscard]] bool known() const noexcept { return m_known; }

private:
    static constexpr std::uint8_t kForget = 64;

    /// The choice with the lowest expected cost over the waits remembered:
    /// a wait shorter than the choice costs its own length, a longer one the
    /// whole choice and a sleep.
    void choose() noexcept {
        m_known = true;
        std::uint32_t slept = m_total;
        std::uint32_t watched_cost = 0;
        std::uint32_t best = slept * kSleepTicks;
        m_watch = 0;
        for (std::size_t i = 0; i < kWatchTicks.size(); ++i) {
            const std::uint32_t shorter = i == 0 ? 0 : kWatchTicks[i - 1];
            watched_cost += m_count[i] * ((shorter + kWatchTicks[i]) / 2);
            slept -= m_count[i];
            const std::uint32_t cost = watched_cost + slept * (kWatchTicks[i] + kSleepTicks);
            if (cost < best) {
                best = cost;
                m_watch = static_cast<std::uint16_t>(kWatchTicks[i]);
            }
        }
    }

    std::array<std::uint8_t, kWatchTicks.size() + 1> m_count{};
    std::uint8_t m_total = 0;
    std::uint8_t m_since_choice = 0;
    bool m_known = false;
    std::uint16_t m_watch = 0;
};

/// The calling thread's paces, one per object it waited on lately.
class ThreadWaitPaces {
public:
    [[nodiscard]] WaitPace& of(std::uint64_t object) noexcept {
        Entry& entry = m_entries[object % m_entries.size()];
        if (entry.object != object) entry = Entry{object, WaitPace{}};
        return entry.pace;
    }

private:
    struct Entry {
        std::uint64_t object = 0;
        WaitPace pace;
    };
    std::array<Entry, 16> m_entries{};
};

/// Watches @p word while it holds @p same, for @p ticks (0: one look). The
/// core rests between two looks: WFE ends when another core writes the word's
/// cache line, or with the event stream 1.35 us later. Returns the value seen
/// last.
inline std::uint32_t watch_word(const std::atomic<std::uint32_t>& word, std::uint32_t same,
                                std::uint64_t ticks) noexcept {
    std::uint32_t seen = word.load(std::memory_order_acquire);
#if defined(__APPLE__) && defined(__aarch64__)
    if (seen != same || ticks == 0) return seen;
    const std::uint64_t start = mach_absolute_time();
    do {
        asm volatile("ldaxr %w0, [%1]" : "=r"(seen) : "r"(&word) : "memory");
        if (seen != same) {
            asm volatile("clrex" ::: "memory");
            return seen;
        }
        asm volatile("wfe" ::: "memory");
    } while (mach_absolute_time() - start < ticks);
    seen = word.load(std::memory_order_acquire);
#else
    (void)same;
    (void)ticks;
#endif
    return seen;
}

}  // namespace vitreo
