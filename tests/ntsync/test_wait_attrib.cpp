// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_wait_attrib.cpp
/// @brief VITREO_WAIT_ATTRIB: ntsync waits attributed to waiting thread x
/// object kind x signalling thread, across two host threads.

#include "core/sync/ntsync.hpp"
#include "core/sync/wait_attrib.hpp"

#include <gtest/gtest.h>
#include <pthread.h>

#include <chrono>
#include <thread>

using namespace vitreo::ntsync;

namespace {

const wait_attrib::Entry* find(const std::vector<wait_attrib::Entry>& entries,
                               const std::string& waiter, const std::string& kind) {
    for (const auto& e : entries) {
        if (e.waiter == waiter && e.kind == kind) return &e;
    }
    return nullptr;
}

struct Enabled {
    Enabled() { wait_attrib::set_enabled_for_testing(true); }
    ~Enabled() { wait_attrib::set_enabled_for_testing(false); }
};

}  // namespace

TEST(WaitAttrib, AWaitIsChargedToTheThreadThatSetTheEvent) {
    Enabled on;
    Manager& m = global();
    const ObjectId event = m.create_event(/*manual_reset=*/false, /*initial=*/false);
    const ObjectId sem = m.create_semaphore(0, 4);
    std::thread waiter([&] {
        pthread_setname_np("attrib-waiter");
        const ObjectId ids[] = {event};
        EXPECT_EQ(m.wait(ids, 1, false, INFINITE_TIMEOUT, 4001), WAIT_OBJECT_0);
        const ObjectId sems[] = {sem};
        EXPECT_EQ(m.wait(sems, 1, false, INFINITE_TIMEOUT, 4001), WAIT_OBJECT_0);
        // Never signalled: charged to "timeout".
        EXPECT_EQ(m.wait(ids, 1, false, 5, 4001), WAIT_TIMEOUT);
    });
    std::thread signaller([&] {
        pthread_setname_np("attrib-signaller");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT_TRUE(m.set_event(event));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const wait_attrib::RoleScope role(wait_attrib::Role::SwapchainWaitable);
        EXPECT_TRUE(m.release_semaphore(sem, 1, nullptr));
    });
    waiter.join();
    signaller.join();
    const auto entries = wait_attrib::snapshot();
    const auto* e = find(entries, "attrib-waiter", "event");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->signaller, "attrib-signaller");
    EXPECT_GE(e->ms, 15.0);
    EXPECT_EQ(e->count, 1u);
    // The signal scope gives the semaphore its role.
    const auto* s = find(entries, "attrib-waiter", "swapchain-waitable");
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->signaller, "attrib-signaller");
    EXPECT_GE(s->ms, 5.0);
    bool timed_out = false;
    for (const auto& t : entries) {
        if (t.waiter == "attrib-waiter" && t.signaller == "timeout") {
            timed_out = true;
            EXPECT_EQ(t.kind, "event");
            EXPECT_GE(t.ms, 4.0);
        }
    }
    EXPECT_TRUE(timed_out);
    const std::string line = wait_attrib::format_line(entries, 1.0);
    EXPECT_EQ(line.rfind("[wait-attrib] ", 0), 0u) << line;
    EXPECT_NE(line.find("attrib-waiter <- event <- attrib-signaller"), std::string::npos) << line;
    m.destroy(event);
    m.destroy(sem);
}

TEST(WaitAttrib, ShortWaitsAndADisabledCollectorRecordNothing) {
    Manager& m = global();
    const ObjectId event = m.create_event(/*manual_reset=*/true, /*initial=*/true);
    const ObjectId ids[] = {event};
    {
        Enabled on;
        // Satisfied at once: under 0.5 ms.
        EXPECT_EQ(m.wait(ids, 1, false, INFINITE_TIMEOUT, 4002), WAIT_OBJECT_0);
        EXPECT_TRUE(wait_attrib::snapshot().empty());
    }
    EXPECT_TRUE(m.reset_event(event));
    std::thread signaller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_TRUE(m.set_event(event));
    });
    EXPECT_EQ(m.wait(ids, 1, false, INFINITE_TIMEOUT, 4002), WAIT_OBJECT_0);
    signaller.join();
    EXPECT_TRUE(wait_attrib::snapshot().empty());
    m.destroy(event);
}

TEST(WaitAttrib, AWaitAllIsChargedToItsLastSignal) {
    Enabled on;
    Manager& m = global();
    const ObjectId a = m.create_event(true, false);
    const ObjectId b = m.create_event(true, false);
    std::thread first([&] {
        pthread_setname_np("attrib-first");
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        EXPECT_TRUE(m.set_event(a));
    });
    std::thread last([&] {
        pthread_setname_np("attrib-last");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        EXPECT_TRUE(m.set_event(b));
    });
    std::thread waiter([&] {
        pthread_setname_np("attrib-all");
        const ObjectId ids[] = {a, b};
        EXPECT_EQ(m.wait(ids, 2, true, INFINITE_TIMEOUT, 4003), WAIT_OBJECT_0);
    });
    first.join();
    last.join();
    waiter.join();
    const auto entries = wait_attrib::snapshot();
    const auto* e = find(entries, "attrib-all", "event");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->signaller, "attrib-last");
    m.destroy(a);
    m.destroy(b);
}

TEST(WaitAttrib, FocusListParsesCommaPrefixes) {
    const auto focus = wait_attrib::parse_thread_list(" GameThread, RenderThread ,,RHIThread ");
    ASSERT_EQ(focus.size(), 3u);
    EXPECT_EQ(focus[0], "GameThread");
    EXPECT_EQ(focus[1], "RenderThread");
    EXPECT_EQ(focus[2], "RHIThread");
    EXPECT_TRUE(wait_attrib::parse_thread_list(nullptr).empty());
    EXPECT_TRUE(wait_attrib::parse_thread_list("").empty());
    EXPECT_TRUE(wait_attrib::is_focus("RenderThread 0", focus));
    EXPECT_TRUE(wait_attrib::is_focus("RHIThread", focus));
    EXPECT_FALSE(wait_attrib::is_focus("RHISubmissionThread", focus));
    EXPECT_FALSE(wait_attrib::is_focus("Foreground Worker #0", focus));
}

TEST(WaitAttrib, FocusThreadsGetTheirOwnLineAndIdleTimeoutsLeaveTheTopFive) {
    using wait_attrib::Entry;
    // Largest first, as snapshot() returns them: six idle pool timeouts that
    // would fill the top five, then the frame threads.
    std::vector<Entry> entries;
    for (int i = 0; i < 6; ++i) {
        entries.push_back(Entry{"Pool #" + std::to_string(i), "event", "timeout", 1000.0 - i, 10});
    }
    entries.push_back(Entry{"GameThread", "event", "RenderThread 0", 11.0, 30});
    entries.push_back(Entry{"RenderThread 0", "event", "RHIThread", 9.0, 30});
    entries.push_back(Entry{"GameThread", "event", "Foreground Worker #0", 4.0, 60});
    entries.push_back(Entry{"GameThread", "event", "timeout", 3.0, 1});
    entries.push_back(Entry{"GameThread", "semaphore", "Background Worker #1", 2.0, 5});
    entries.push_back(Entry{"Pool #9", "event", "GameThread", 1.5, 2});
    const auto focus = wait_attrib::parse_thread_list("GameThread,RenderThread");
    const auto lines = wait_attrib::format_window(entries, 1.0, focus);
    ASSERT_EQ(lines.size(), 3u);
    const std::string& global = lines[0];
    // total= and buckets= still count every bucket, the idle ones included.
    EXPECT_EQ(global.rfind("[wait-attrib] window=1.00s buckets=12 total=6015.5ms/s top:", 0), 0u)
        << global;
    EXPECT_EQ(global.find("<- timeout 1000.0"), std::string::npos) << global;
    EXPECT_NE(global.find("GameThread <- event <- RenderThread 0 11.0ms/s (n=30)"),
              std::string::npos) << global;
    // A focus thread's own timeout stays.
    EXPECT_NE(global.find("GameThread <- event <- timeout 3.0ms/s"), std::string::npos) << global;
    // A non-focus waiter woken by a real signal is eligible, but sixth here.
    EXPECT_EQ(global.find("Pool #9"), std::string::npos) << global;
    // GameThread first (20 ms/s), its top three only.
    EXPECT_EQ(lines[1],
              "[wait-attrib] thread=\"GameThread\" total=20.0ms/s top: event <- RenderThread 0 "
              "11.0ms/s (n=30); event <- Foreground Worker #0 4.0ms/s (n=60); event <- timeout "
              "3.0ms/s (n=1)");
    EXPECT_EQ(lines[2],
              "[wait-attrib] thread=\"RenderThread 0\" total=9.0ms/s top: event <- RHIThread "
              "9.0ms/s (n=30)");
    // No focus list: just the global line.
    EXPECT_EQ(wait_attrib::format_window(entries, 1.0, {}).size(), 1u);
}
