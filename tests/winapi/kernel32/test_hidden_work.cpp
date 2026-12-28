// SPDX-License-Identifier: LGPL-2.1-only
/// @file test_hidden_work.cpp
/// @brief How much a thread that works for nobody may compute.

#include <gtest/gtest.h>

#include <winapi/system/ntdll/thread/hidden_work.hpp>

#include <map>
#include <vector>

namespace vitreo::winapi {
namespace {

using namespace std::chrono_literals;
using Clock = HiddenWorkLimit::Clock;
using Nanoseconds = HiddenWorkLimit::Nanoseconds;

/// Threads that compute as much as they are let, looked at as the window
/// activity monitor does: every 250 ms, and when a turn is over.
class Machine {
public:
    struct Thread {
        double demand{1.0}; ///< the part of a core it would use
        Nanoseconds cpu{0};
        Clock::time_point rests_until{};
        Nanoseconds longest_rest{0};
    };
    std::map<u32, Thread> threads;

    void run(Nanoseconds span) {
        const auto end = now + span;
        while (now < end) {
            std::vector<HiddenWorkLimit::Thread> used;
            for (const auto& [id, thread] : threads) used.push_back({id, thread.cpu});
            const auto again = limit.look(now, used, [&](u32 id, Clock::time_point until) {
                Thread& thread = threads.at(id);
                thread.rests_until = until;
                thread.longest_rest = std::max(thread.longest_rest, Nanoseconds(until - now));
            });
            if (again) {
                EXPECT_GT(*again, now);
            }
            const auto next = again ? std::min(*again, now + 250ms) : now + 250ms;
            for (auto& [id, thread] : threads) {
                const auto from = std::max(now, thread.rests_until);
                if (from < next) {
                    thread.cpu += std::chrono::duration_cast<Nanoseconds>(
                        (next - from) * thread.demand);
                }
            }
            now = next;
        }
    }

    HiddenWorkLimit limit;
    Clock::time_point now{1000s};
};

double seconds(Nanoseconds time) { return std::chrono::duration<double>(time).count(); }

TEST(HiddenWorkLimitTest, AThreadThatComputesWithoutEndKeepsASixteenth) {
    Machine machine;
    machine.threads[8] = {};
    // Its savings, and what it earned meanwhile, go first.
    machine.run(60s);
    EXPECT_NEAR(seconds(machine.threads[8].cpu), 60, 0.3);
    machine.run(10s);
    const auto before = machine.threads[8].cpu;
    machine.run(100s);
    EXPECT_NEAR(seconds(machine.threads[8].cpu - before), 100.0 / 16, 0.5);
    // Nobody who needs an answer from it waits for long.
    EXPECT_GT(machine.threads[8].longest_rest, 300ms);
    EXPECT_LE(machine.threads[8].longest_rest, 400ms);
}

TEST(HiddenWorkLimitTest, OccasionalWorkNeverRests) {
    Machine machine;
    machine.threads[8].demand = 0.06;  // under a sixteenth
    machine.threads[12].demand = 0;
    for (int minute = 0; minute < 10; ++minute) {
        machine.run(60s);
        // Half a minute of work at full speed now and then.
        machine.threads[12].cpu += 3s;
    }
    EXPECT_EQ(machine.threads[8].longest_rest, 0ns);
    EXPECT_EQ(machine.threads[12].longest_rest, 0ns);
}

TEST(HiddenWorkLimitTest, QuietTimeIsSavedUpToAMinute) {
    Machine machine;
    Machine::Thread& thread = machine.threads[8];
    machine.run(120s);
    ASSERT_GT(thread.longest_rest, 0ns);
    // 160 s without work earn 10 s of it.
    thread.demand = 0;
    machine.run(160s);
    thread = {1.0, thread.cpu, {}, 0ns};
    machine.run(10s);
    EXPECT_EQ(thread.longest_rest, 0ns);
    machine.run(2s);
    EXPECT_GT(thread.longest_rest, 0ns);
    // An hour does not earn more than a minute.
    thread.demand = 0;
    machine.run(3600s);
    thread = {1.0, thread.cpu, {}, 0ns};
    machine.run(60s);
    EXPECT_EQ(thread.longest_rest, 0ns);
    machine.run(8s);
    EXPECT_GT(thread.longest_rest, 0ns);
}

TEST(HiddenWorkLimitTest, EachThreadHasItsOwn) {
    Machine machine;
    machine.threads[8] = {};
    machine.threads[12].demand = 0.05;
    machine.run(180s);
    EXPECT_GT(machine.threads[8].longest_rest, 0ns);
    EXPECT_EQ(machine.threads[12].longest_rest, 0ns);
    EXPECT_NEAR(seconds(machine.threads[12].cpu), 180 * 0.05, 0.1);
}

TEST(HiddenWorkLimitTest, ANewThreadWithAnOldIdStartsAnew) {
    Machine machine;
    machine.threads[8] = {};
    machine.run(120s);
    machine.threads.erase(8);
    machine.run(1s);
    machine.threads[8] = {};
    machine.run(60s);
    EXPECT_EQ(machine.threads[8].longest_rest, 0ns);
}

TEST(HiddenWorkLimitTest, ResetGivesTheSavingsBack) {
    Machine machine;
    machine.threads[8] = {};
    machine.run(120s);
    machine.limit.reset();
    machine.threads[8] = {1.0, machine.threads[8].cpu, {}, 0ns};
    machine.run(60s);
    EXPECT_EQ(machine.threads[8].longest_rest, 0ns);
}

} // namespace
} // namespace vitreo::winapi
