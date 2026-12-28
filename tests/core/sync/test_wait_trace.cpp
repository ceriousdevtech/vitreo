// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_wait_trace.cpp
/// @brief The wait recorder names what a thread waited for, how long, and who
/// ended the wait, in the file tools/wait_chain.py reads.

#include "core/sync/adaptive_mutex.hpp"
#include "core/sync/striped_rwlock.hpp"
#include "core/sync/timed_condition.hpp"
#include "platform/host_address_wait.hpp"

#include <vitreo/wait_trace.hpp>

#include <gtest/gtest.h>

#include <mach/mach_time.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace trace = vitreo::diagnostics::wait_trace;
using namespace std::chrono_literals;
using vitreo::u32;
using vitreo::u64;
using vitreo::u8;

struct Thread {
    u32 number{0};
    std::string start;
    std::vector<trace::Event> events;
};

/// The names of the last recording read.
std::map<u64, std::string> g_names;

/// The recording's threads by name, read as the script reads the file.
std::map<std::string, Thread> stop_and_read() {
    const std::string path = "/tmp/vitreo-wait-trace-test." + std::to_string(::getpid());
    EXPECT_TRUE(trace::stop_for_testing(path.c_str()));
    std::map<std::string, Thread> threads;
    std::FILE* const file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return threads;
    struct { char magic[4]; u32 threads; u64 began, ended, steady, rate; } header{};
    EXPECT_EQ(std::fread(&header, sizeof(header), 1, file), 1u);
    EXPECT_EQ(std::memcmp(header.magic, "VWT2", 4), 0);
    for (u32 i = 0; i < header.threads; ++i) {
        struct { u32 number, events; u64 host_tid, dropped; char name[64], start[64]; } t{};
        EXPECT_EQ(std::fread(&t, sizeof(t), 1, file), 1u);
        Thread& thread = threads[t.name];
        thread.number = t.number;
        thread.start = t.start;
        thread.events.resize(t.events);
        EXPECT_EQ(std::fread(thread.events.data(), sizeof(trace::Event), t.events, file), t.events);
    }
    g_names.clear();
    u64 names = 0;
    EXPECT_EQ(std::fread(&names, sizeof(names), 1, file), 1u);
    for (u64 i = 0; i < names; ++i) {
        struct { u64 object; char text[120]; } one{};
        EXPECT_EQ(std::fread(&one, sizeof(one), 1, file), 1u);
        g_names[one.object] = one.text;
    }
    EXPECT_TRUE(g_names.contains(0)) << "the program's slide";
    EXPECT_EQ(std::fgetc(file), EOF);
    std::fclose(file);
    ::unlink(path.c_str());
    return threads;
}

double ms(const trace::Event& e) {
    mach_timebase_info_data_t base{};
    mach_timebase_info(&base);
    return static_cast<double>(e.ended - e.began) * base.numer / base.denom / 1e6;
}

const trace::Event* only(const Thread& thread, trace::Kind kind) {
    const trace::Event* found = nullptr;
    for (const auto& e : thread.events) {
        if (e.kind != kind) continue;
        EXPECT_EQ(found, nullptr) << "more than one event of this kind";
        found = &e;
    }
    return found;
}

template <class F>
std::thread named(const char* name, F body) {
    return std::thread([name, body] {
        ::pthread_setname_np(name);
        body();
    });
}

TEST(WaitTraceTest, NamesTheObjectTheLengthAndTheWaker) {
    u32 word = 0;
    trace::start_for_testing();
    auto waiter = named("trace-waiter", [&] {
        const trace::Reason why(trace::Kind::NtObject, 77);
        while (std::atomic_ref<u32>(word).load() == 0) {
            (void)vitreo::platform::address_wait(&word, 0, 4, ::vitreo::platform::kAddressWaitNone);
        }
    });
    auto waker = named("trace-waker", [&] {
        std::this_thread::sleep_for(30ms);
        std::atomic_ref<u32>(word).store(1);
        (void)vitreo::platform::address_wake_all(&word, 4, ::vitreo::platform::kAddressWakeNone);
    });
    waiter.join();
    waker.join();
    const auto threads = stop_and_read();
    ASSERT_TRUE(threads.contains("trace-waiter"));
    ASSERT_TRUE(threads.contains("trace-waker"));
    const auto* e = only(threads.at("trace-waiter"), trace::Kind::NtObject);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->object, 77u);
    EXPECT_GE(ms(*e), 20.0);
    EXPECT_EQ(e->waker, threads.at("trace-waker").number);
    EXPECT_GE(e->core, 1u);
    EXPECT_LE(e->core, std::thread::hardware_concurrency());
    EXPECT_GE(e->woken, e->began);
    EXPECT_LE(e->woken, e->ended);
}

TEST(WaitTraceTest, AConditionsKeyDecidesWhoEndedTheWait) {
    std::mutex mutex;
    trace::Condition<std::condition_variable> cv{trace::Kind::VkQueue};
    int mine = 0;
    bool done = false;
    trace::start_for_testing();
    auto waiter = named("trace-waiter", [&] {
        const trace::Reason why(trace::Kind::VkFence, 5, 0x1234);
        std::unique_lock lock(mutex);
        while (!done) cv.wait(lock);
    });
    // Another object's wake first: the same wait goes on.
    auto other = named("trace-other", [&] {
        std::this_thread::sleep_for(20ms);
        const std::lock_guard lock(mutex);
        ++mine;
        cv.notify_all();
    });
    other.join();
    auto signaller = named("trace-signaller", [&] {
        std::this_thread::sleep_for(20ms);
        const std::lock_guard lock(mutex);
        done = true;
        trace::signalled(0x1234);
        cv.notify_all();
    });
    signaller.join();
    waiter.join();
    const auto threads = stop_and_read();
    const auto* e = only(threads.at("trace-waiter"), trace::Kind::VkFence);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->object, 5u);
    EXPECT_GE(ms(*e), 30.0);
    EXPECT_EQ(e->waker, threads.at("trace-signaller").number);
}

TEST(WaitTraceTest, RecordsVitreosOwnLocksAndSleeps) {
    vitreo::AdaptiveMutex adaptive;
    vitreo::StripedRwLock striped;
    adaptive.lock();
    striped.lock();
    trace::start_for_testing();
    auto one = named("trace-adaptive", [&] { adaptive.lock(); adaptive.unlock(); });
    auto two = named("trace-striped", [&] { striped.lock_shared(); striped.unlock_shared(); });
    auto three = named("trace-sleep", [&] {
        vitreo::suspend_until(std::chrono::steady_clock::now() + 15ms);
    });
    std::this_thread::sleep_for(30ms);
    adaptive.unlock();
    striped.unlock();
    one.join();
    two.join();
    three.join();
    const auto threads = stop_and_read();
    for (const char* name : {"trace-adaptive", "trace-striped"}) {
        const auto* e = only(threads.at(name), trace::Kind::HostLock);
        ASSERT_NE(e, nullptr) << name;
        EXPECT_GE(ms(*e), 15.0) << name;
    }
    const auto* slept = only(threads.at("trace-sleep"), trace::Kind::Sleep);
    ASSERT_NE(slept, nullptr);
    EXPECT_NEAR(static_cast<double>(slept->object) / 1e6, 15.0, 1.0);
    EXPECT_GE(ms(*slept), 14.0);
}

TEST(WaitTraceTest, EverySleepIsItsOwnEvent) {
    trace::start_for_testing();
    named("trace-poller", [] {
        for (int i = 0; i < 5; ++i) {
            vitreo::suspend_until(std::chrono::steady_clock::now() + 1ms);
        }
    }).join();
    const auto threads = stop_and_read();
    const auto& events = threads.at("trace-poller").events;
    ASSERT_EQ(events.size(), 5u);
    for (const auto& e : events) {
        EXPECT_EQ(e.kind, trace::Kind::Sleep);
        EXPECT_GE(ms(e), 0.9);
    }
}

TEST(WaitTraceTest, ShortWaitsAreKeptAsASum) {
    trace::start_for_testing();
    named("trace-short", [] {
        for (int i = 0; i < 100; ++i) {
            const u64 until = trace::now();
            trace::waited(trace::Kind::HostLock, 1, until - 72, {});  // 3 us
        }
        trace::mark(trace::Kind::Submit, 0);
        trace::mark(trace::Kind::Submit, 0);
    }).join();
    const auto threads = stop_and_read();
    const auto& events = threads.at("trace-short").events;
    ASSERT_EQ(events.size(), 2u);
    EXPECT_GE(events[0].short_waits_us, 300u);
    EXPECT_LT(events[0].short_waits_us, 500u);
    EXPECT_EQ(events[1].short_waits_us, 0u);
}

TEST(WaitTraceTest, SaysWhetherAWaitWasSignalledOrTimedOut) {
    u32 word = 0;
    std::mutex mutex;
    trace::Condition<std::condition_variable> cv{trace::Kind::VkQueue};
    trace::start_for_testing();
    named("trace-timeouts", [&] {
        (void)vitreo::platform::address_wait_with_timeout(&word, 0, 4, ::vitreo::platform::kAddressWaitNone,
                                                          OS_CLOCK_MACH_ABSOLUTE_TIME, 2'000'000);
        std::unique_lock lock(mutex);
        EXPECT_FALSE(cv.wait_for(lock, 2ms, [] { return false; }));
    }).join();
    auto waiter = named("trace-signalled", [&] {
        while (std::atomic_ref<u32>(word).load() == 0) {
            (void)vitreo::platform::address_wait_with_timeout(
                &word, 0, 4, ::vitreo::platform::kAddressWaitNone, OS_CLOCK_MACH_ABSOLUTE_TIME, 5'000'000'000);
        }
    });
    std::this_thread::sleep_for(20ms);
    std::atomic_ref<u32>(word).store(1);
    (void)vitreo::platform::address_wake_all(&word, 4, ::vitreo::platform::kAddressWakeNone);
    waiter.join();
    const auto threads = stop_and_read();
    const auto& late = threads.at("trace-timeouts").events;
    ASSERT_EQ(late.size(), 2u);
    EXPECT_EQ(late[0].end, trace::End::TimedOut);
    EXPECT_EQ(late[1].end, trace::End::TimedOut);
    const auto& woken = threads.at("trace-signalled").events;
    ASSERT_EQ(woken.size(), 1u);
    EXPECT_EQ(woken[0].end, trace::End::Signalled);
}

TEST(WaitTraceTest, NamesObjectsAndWhereAThreadStarted) {
    trace::set_symbolizer([](u64 address) {
        return address == 0x401000 ? std::string("game.exe+0x1000") : std::string();
    });
    trace::start_for_testing();
    named("trace-guest", [] {
        trace::guest_thread(0x401000);
        trace::name(0x9000, "Ready");
        trace::name(0x9000, "Ready");
        trace::mark(trace::Kind::Submit, 0);
    }).join();
    const auto threads = stop_and_read();
    trace::set_symbolizer({});
    EXPECT_EQ(threads.at("trace-guest").start, "game.exe+0x1000");
    ASSERT_TRUE(g_names.contains(0x9000));
    EXPECT_EQ(g_names.at(0x9000), "Ready");
    trace::start_for_testing();
    (void)stop_and_read();
    EXPECT_FALSE(g_names.contains(0x9000)) << "a name of the recording before";
}

TEST(WaitTraceTest, TranslationIsOneEventPerRunAndCountsNestedWorkOnce) {
    trace::start_for_testing();
    named("trace-translate", [] {
        const auto busy = [](std::chrono::microseconds time) {
            const auto until = std::chrono::steady_clock::now() + time;
            while (std::chrono::steady_clock::now() < until) {}
        };
        for (int i = 0; i < 3; ++i) {
            const trace::Translating fetch(1);
            busy(100us);
            const trace::Translating compile(0);
            busy(100us);
        }
        const trace::Translating nothing(1, false);
        busy(200us);
        const trace::Translating later(1);
        busy(100us);
    }).join();
    const auto threads = stop_and_read();
    const auto& events = threads.at("trace-translate").events;
    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].kind, trace::Kind::Translate);
    EXPECT_EQ(events[0].object, 3u);
    EXPECT_LE(events[0].woken, events[0].ended - events[0].began);
    EXPECT_NEAR(static_cast<double>(events[0].woken) /
                    static_cast<double>(events[0].ended - events[0].began), 1.0, 0.1);
    EXPECT_EQ(events[1].object, 1u);
}

TEST(WaitTraceTest, ARunOfYieldsIsOneEventAndASecondRecordingStartsEmpty) {
    trace::start_for_testing();
    named("trace-yields", [] {
        for (int i = 0; i < 100; ++i) trace::yielded(trace::now());
    }).join();
    auto threads = stop_and_read();
    const auto* e = only(threads.at("trace-yields"), trace::Kind::Yield);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->object, 100u);

    trace::mark(trace::Kind::Submit, 1);  // this thread's ring exists
    trace::start_for_testing();
    trace::mark(trace::Kind::Present, 9);
    threads = stop_and_read();
    ASSERT_EQ(threads.size(), 1u);
    ASSERT_EQ(threads.begin()->second.events.size(), 1u);
    EXPECT_EQ(threads.begin()->second.events[0].object, 9u);
}

TEST(WaitTraceTest, OffRecordsNothing) {
    ASSERT_FALSE(trace::on());
    u32 word = 0;
    (void)vitreo::platform::address_wait_with_timeout(&word, 0, 4, ::vitreo::platform::kAddressWaitNone,
                                                      OS_CLOCK_MACH_ABSOLUTE_TIME, 1'000'000);
    trace::start_for_testing();
    EXPECT_TRUE(stop_and_read().empty());
}

/// The CPU time recording adds to one wait and one wake, on top of the kernel
/// calls they already make. Printed, not judged: a loaded machine decides. Two
/// threads handing a word over cannot show it: whoever is a little later finds
/// the word changed and does not sleep at all.
TEST(WaitTraceTest, CostOfRecordingOneWait) {
    constexpr int kRounds = 50000;
    const auto ns = [](auto body) {
        double best = 1e9;
        for (int pass = 0; pass < 5; ++pass) {
            const u64 before = ::clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            for (int i = 0; i < kRounds; ++i) body(static_cast<u64>(i));
            const u64 after = ::clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            best = std::min(best, static_cast<double>(after - before) / kRounds);
        }
        return best;
    };
    int word = 0;
    trace::start_for_testing();
    const double wake = ns([&](u64) { trace::signalled(&word); });
    const double wait = ns([&](u64 i) {
        const trace::Reason why(trace::Kind::NtObject, i);
        const u64 began = trace::now() - 100'000;  // long enough to be kept
        const auto now = trace::Reason::current();
        trace::waited(now.kind, now.object, began, trace::last_signal(reinterpret_cast<u64>(&word), began));
    });
    const auto threads = stop_and_read();
    ASSERT_EQ(threads.size(), 1u);
    EXPECT_GE(threads.begin()->second.events.size(), static_cast<std::size_t>(kRounds));
    std::printf("recording: %.0f ns per wait, %.0f ns per wake\n", wait, wake);
}

}  // namespace
