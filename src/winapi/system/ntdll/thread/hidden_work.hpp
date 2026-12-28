// SPDX-License-Identifier: LGPL-2.1-only
/// @file hidden_work.hpp
/// @brief Limits the processor time of threads whose work nobody can see.
///
/// A program that is completely hidden behind a game may go on redrawing its
/// pages in helper processes, and each of them can take most of a processor core
/// for as long as the game runs. The game pays for it even when other cores are
/// free: under load the processor's clock depends on its temperature, and every
/// other computation adds heat.
///
/// Windows promises a thread no share of a processor, only that it gets its
/// turns. Such a thread therefore still gets its turns, but few of them.

#pragma once

#include <vitreo/common.hpp>

#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>

namespace vitreo::winapi::inline ntdll {

class HiddenWorkLimit {
public:
    using Clock = std::chrono::steady_clock;
    using Nanoseconds = std::chrono::nanoseconds;

    /// A thread earns this part of the time that passes,
    static constexpr int kShare = 16;
    /// saves up to a minute of it, which is also what it starts with, so
    /// loading a page or answering a request is as fast as ever,
    static constexpr Nanoseconds kSavings = std::chrono::minutes(1);
    /// and with nothing saved computes for this long at a time.
    static constexpr Nanoseconds kTurn = std::chrono::milliseconds(25);

    struct Thread {
        u32 id{0};
        Nanoseconds cpu{0}; ///< Everything it has computed so far.
    };
    using Rest = std::function<void(u32 id, Clock::time_point until)>;

    /// Looks at the threads of the process at @p now and calls @p rest for each
    /// one that has used more than it had. Returns when to look again: after
    /// the first turn that follows a rest. nullopt while nobody rests.
    std::optional<Clock::time_point> look(Clock::time_point now,
                                          std::span<const Thread> threads,
                                          const Rest& rest);

    /// Every thread starts with its savings again.
    void reset() { m_accounts.clear(); }

private:
    struct Account {
        Clock::time_point at;
        Nanoseconds cpu{0};
        Nanoseconds left{kSavings};
        Clock::time_point rests_until{};
        bool alive{true};
    };
    std::unordered_map<u32, Account> m_accounts;
};

} // namespace vitreo::winapi::ntdll
