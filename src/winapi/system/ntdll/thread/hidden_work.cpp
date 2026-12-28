// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/system/ntdll/thread/hidden_work.hpp"

#include <algorithm>

namespace vitreo::winapi::inline ntdll {

std::optional<HiddenWorkLimit::Clock::time_point> HiddenWorkLimit::look(
    Clock::time_point now, std::span<const Thread> threads, const Rest& rest) {
    std::optional<Clock::time_point> again;
    for (auto& [id, account] : m_accounts) account.alive = false;
    for (const Thread& thread : threads) {
        const auto [entry, unknown] =
            m_accounts.try_emplace(thread.id, Account{now, thread.cpu});
        Account& account = entry->second;
        account.alive = true;
        if (unknown) continue;
        if (now >= account.rests_until) {
            const Nanoseconds earned = (now - account.at) / kShare;
            const Nanoseconds used = std::max(thread.cpu - account.cpu, Nanoseconds::zero());
            // What it owes stays within a turn: it is not to rest for longer
            // than somebody would wait for an answer.
            account.left = std::max(std::min(account.left + earned, kSavings) - used, -kTurn);
            account.at = now;
            account.cpu = thread.cpu;
            if (account.left >= Nanoseconds::zero()) continue;
            account.rests_until = now + -account.left * kShare;
            rest(thread.id, account.rests_until);
        }
        const auto turn_over = account.rests_until + kTurn;
        again = again ? std::min(*again, turn_over) : turn_over;
    }
    std::erase_if(m_accounts, [](const auto& entry) { return !entry.second.alive; });
    return again;
}

} // namespace vitreo::winapi::ntdll
