// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_d3d12_drawn_pipelines.cpp
/// @brief DrawnPipelineList: what one run used is known to the next, the file
///        stays bounded, and a damaged one costs its damaged entries only.
///        And the order the build pool takes its work in.

#include "core/memory/guest_memory.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/translation_cache.hpp"
#include "winapi/graphics/d3d12/d3d12_drawn_pipelines.hpp"
#include "winapi/graphics/d3d12/d3d12_internal.hpp"

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi {

/// The pool's queues without its threads: nothing is built.
struct d3d12::BuildPoolTestAccess {
    using Pool = Frontend::BuildPool;
    using Clock = std::chrono::steady_clock;
    explicit BuildPoolTestAccess(Pool& p) : pool(p) {
        pool.m_background_threads = 8;
        pool.m_precache_threads = 3;
    }
    ~BuildPoolTestAccess() {
        pool.m_urgent.clear();
        pool.m_listed.clear();
        pool.m_new.clear();
        pool.m_related.clear();
        pool.m_queue.clear();
    }
    /// Pipelines are told apart by a made-up address that is never read.
    void add(usize id, bool listed, u64 shader, bool waited_for = false) {
        add(id, waited_for ? Pool::Order::Waited : listed ? Pool::Order::Listed : Pool::Order::Rest,
            shader);
    }
    void add(usize id, Pool::Order order, u64 shader = 0) {
        pool.enqueue({nullptr, reinterpret_cast<PipelineState*>(id)}, order, shader);
    }
    bool background_only() { return pool.m_urgent.empty(); }
    /// What the creations of one burst may still wait at @p now, after
    /// @p waited more.
    Clock::duration wait_left(Clock::time_point now, Clock::duration waited) {
        pool.m_creation_waited += waited;
        return pool.creation_wait_left(now);
    }
    void bind(usize id) {
        pool.m_urgent.push_back({nullptr, reinterpret_cast<PipelineState*>(id), true});
        ++pool.m_frame_waits;
    }
    /// The next one's id, 0 for none, 1000 for the part of a compile. It is
    /// running until done().
    usize take() {
        Pool::Work work;
        if (!pool.take(work, Clock::now())) return 0;
        const usize id = work.parts ? 1000 : reinterpret_cast<usize>(work.item.pso);
        running[id] = std::move(work);
        return id;
    }
    void done(usize id) {
        pool.finished(running.at(id));
        running.erase(id);
    }
    usize take_and_finish() {
        const usize id = take();
        if (id != 0) done(id);
        return id;
    }
    /// Frames until @p now, for as long as it takes to be in play.
    void play(Clock::time_point now) { frames(now - std::chrono::seconds(10), now); }
    bool in_play(Clock::time_point now) { return pool.in_play(now); }
    bool overdue(Clock::time_point now) { return pool.frame_overdue(now); }
    void frames(Clock::time_point first, Clock::time_point last,
                Clock::duration gap = std::chrono::milliseconds(20)) {
        const auto ns = [](Clock::duration d) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
        };
        pool.m_steady_since_ns = ns(first.time_since_epoch());
        pool.m_last_present_ns = ns(last.time_since_epoch());
        pool.m_last_gap_ns = ns(gap);
    }
    /// The pool believes it has a thread; the caller is that one.
    void pretend_thread() {
        pool.m_threads.emplace_back([] {});
        pool.m_threads.back().join();
    }
    void forget_thread() { pool.m_threads.clear(); }
    /// Real workers. They end with stop().
    void start_workers(int count) {
        std::lock_guard lock(pool.m_mutex);
        for (int i = 0; i < count; ++i) pool.m_threads.emplace_back([this] { pool.worker(); });
    }
    /// Listed pipelines that are compiled already: a worker passes over them.
    void add_finished(int count) {
        std::lock_guard lock(pool.m_mutex);
        for (int i = 0; i < count; ++i) {
            auto build = std::make_shared<DeferredPipelineBuild>();
            build->state = DeferredPipelineBuild::State::Done;
            pool.enqueue({std::move(build), nullptr}, Pool::Order::Listed, 0);
        }
    }
    /// Metal's cache keeps nothing more of what the backlog compiles.
    void no_spare_room() {
        pool.m_spare_room = [] { return false; };
    }
    void queue(PipelineState& pso, Pool::Order order, u64 shader = 0) {
        std::lock_guard lock(pool.m_mutex);
        pool.enqueue({pso.deferred, &pso}, order, shader);
        pool.m_wake.notify_all();
    }
    /// Waits until the workers have nothing left to do.
    bool drained(Clock::duration limit) {
        for (const Clock::time_point end = Clock::now() + limit; Clock::now() < end;) {
            {
                std::lock_guard lock(pool.m_mutex);
                if (pool.m_urgent.empty() && pool.m_listed.empty() && pool.m_new.empty() &&
                    pool.m_related.empty() && pool.m_queue.empty() &&
                    pool.m_urgent_running == 0 && pool.m_background_running == 0) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return false;
    }
    /// As a worker does: waits for the parts of a compile and helps with them.
    void help_with_parts() {
        for (;;) {
            Pool::Work work;
            {
                std::lock_guard lock(pool.m_mutex);
                if (!pool.take(work, Clock::now())) continue;
            }
            ASSERT_NE(work.parts, nullptr);
            work.parts->run(work.part);
            std::lock_guard lock(pool.m_mutex);
            pool.finished(work);
            return;
        }
    }
    using Order = Pool::Order;
    static unsigned play_threads(unsigned before, double idle, unsigned running, unsigned most) {
        return Pool::play_threads(before, idle, running, most);
    }
    usize retired() const { return pool.m_retired.size(); }
    void destroy_retired() { pool.destroy_retired(); }
    void create(Clock::time_point at, int count) {
        for (int i = 0; i < count; ++i) pool.count_creation(at);
    }
    Pool& pool;
    std::map<usize, Pool::Work> running;
};

namespace {

namespace fs = std::filesystem;

class D3D12DrawnPipelineList : public ::testing::Test {
protected:
    void SetUp() override {
        dir = fs::temp_directory_path() / ("vitreo-drawn-pipelines-" + std::to_string(::getpid()));
        fs::remove_all(dir);
        file = dir / "program.bin";
    }
    void TearDown() override { fs::remove_all(dir); }
    static constexpr usize kHeader = 16;
    static constexpr usize kRecord = 16;
    fs::path dir;
    fs::path file;
};

TEST_F(D3D12DrawnPipelineList, TheNextRunKnowsWhatThisOneUsed) {
    {
        DrawnPipelineList run(file.string());
        EXPECT_EQ(run.size(), 0u);
        run.note(11);
        run.note(12);
        run.note(11);
        // Known to later runs, not to this one's own creations.
        EXPECT_FALSE(run.listed(11));
        EXPECT_FALSE(fs::exists(file));
        run.flush();
        run.note(13);
        run.flush();
        EXPECT_EQ(fs::file_size(file), kHeader + 3 * kRecord);
    }
    DrawnPipelineList next(file.string());
    EXPECT_EQ(next.size(), 3u);
    EXPECT_TRUE(next.listed(11) && next.listed(12) && next.listed(13));
    EXPECT_FALSE(next.listed(14));
    // What is in the file already is not written again.
    next.note(12);
    next.flush();
    EXPECT_EQ(fs::file_size(file), kHeader + 3 * kRecord);
}

TEST_F(D3D12DrawnPipelineList, ADamagedFileLosesItsDamagedEntriesOnly) {
    {
        DrawnPipelineList run(file.string());
        for (u64 i = 1; i <= 4; ++i) run.note(i);
        run.flush();
    }
    // Cut short within the last entry, and the second one overwritten.
    fs::resize_file(file, fs::file_size(file) - 5);
    {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(kHeader + kRecord));
        f.put('\x55');
    }
    {
        DrawnPipelineList run(file.string());
        EXPECT_EQ(run.size(), 2u);
        EXPECT_TRUE(run.listed(1) && run.listed(3));
        run.note(9);
        run.flush();
    }
    EXPECT_EQ(fs::file_size(file), kHeader + 3 * kRecord);
    EXPECT_EQ(DrawnPipelineList(file.string()).size(), 3u);
    // No list at all: the start of a new one.
    std::ofstream(file, std::ios::binary | std::ios::trunc) << "something else entirely";
    DrawnPipelineList run(file.string());
    EXPECT_EQ(run.size(), 0u);
    run.note(5);
    run.flush();
    EXPECT_TRUE(DrawnPipelineList(file.string()).listed(5));
}

TEST_F(D3D12DrawnPipelineList, AFileDeletedMeanwhileIsWrittenWhole) {
    DrawnPipelineList run(file.string());
    run.note(1);
    run.flush();
    fs::remove_all(dir);
    run.note(2);
    run.flush();
    const DrawnPipelineList next(file.string());
    EXPECT_TRUE(next.listed(1) && next.listed(2));
}

TEST_F(D3D12DrawnPipelineList, TheListStaysBoundedAndKeepsWhatIsUsed) {
    constexpr usize kMax = DrawnPipelineList::MAX_ENTRIES;
    {
        DrawnPipelineList run(file.string());
        for (u64 i = 1; i <= kMax; ++i) run.note(i);
        run.flush();
    }
    {
        DrawnPipelineList run(file.string());
        ASSERT_EQ(run.size(), kMax);
        run.note(1);  // the oldest entry, used again
        run.note(kMax + 1);
        run.flush();
    }
    const DrawnPipelineList next(file.string());
    EXPECT_EQ(next.size(), kMax / 4 * 3);
    EXPECT_TRUE(next.listed(1));
    EXPECT_TRUE(next.listed(kMax) && next.listed(kMax + 1));
    EXPECT_FALSE(next.listed(2));
}

TEST_F(D3D12DrawnPipelineList, WithoutAPathNothingIsKept) {
    DrawnPipelineList run("");
    run.note(1);
    run.flush();
    EXPECT_EQ(run.size(), 0u);
    EXPECT_FALSE(run.listed(1));
}

class D3D12BuildPoolOrder : public ::testing::Test {
protected:
    GuestMemory memory;
    Frontend frontend{memory, true, ::vitreo::graphics::MetalDevice::instance()};
    BuildPoolTestAccess pool{frontend.m_build_pool};
};

TEST_F(D3D12BuildPoolOrder, BoundThenListedThenNewThenRelatedThenTheRest) {
    pool.add(1, false, 100);
    pool.add(2, false, 200);
    pool.add(3, true, 300);
    pool.add(4, false, 200);
    pool.add(5, false, 0);
    pool.add(7, BuildPoolTestAccess::Order::New);
    frontend.m_build_pool.shader_used(200);
    pool.add(6, false, 200);  // its shader is drawn with already
    pool.bind(5);
    EXPECT_EQ(pool.take_and_finish(), 5u);
    EXPECT_EQ(pool.take_and_finish(), 3u);
    EXPECT_EQ(pool.take_and_finish(), 7u);
    std::vector<usize> related{pool.take_and_finish(), pool.take_and_finish(),
                               pool.take_and_finish()};
    std::sort(related.begin(), related.end());
    EXPECT_EQ(related, (std::vector<usize>{2, 4, 6}));
    // The rest in order; what was moved ahead is still in it, and a worker
    // passes over a build that is not Queued any more.
    EXPECT_EQ(pool.take_and_finish(), 1u);
    EXPECT_EQ(pool.take_and_finish(), 2u);
    EXPECT_EQ(pool.take_and_finish(), 4u);
    EXPECT_EQ(pool.take_and_finish(), 5u);
    EXPECT_EQ(pool.take_and_finish(), 0u);
}

TEST_F(D3D12BuildPoolOrder, InPlayTheBacklogHasItsShareOfTheWorkers) {
    for (usize id = 1; id <= 4; ++id) pool.add(id, false, 0);
    pool.play(std::chrono::steady_clock::now());
    EXPECT_EQ(pool.take(), 1u);
    EXPECT_EQ(pool.take(), 2u);
    EXPECT_EQ(pool.take(), 0u);
    // What an earlier run used is not held to two.
    pool.add(9, true, 0);
    EXPECT_EQ(pool.take(), 9u);
    EXPECT_EQ(pool.take(), 0u);
    pool.done(1);
    EXPECT_EQ(pool.take(), 3u);
    // Out of play more of them take some.
    pool.frames({}, {});
    EXPECT_EQ(pool.take(), 4u);
}

// A start: the threads that create the pipelines need cores beside the backlog
// they make, whose compiles take one each in Metal's service.
TEST_F(D3D12BuildPoolOrder, CreationInBulkLimitsItsBacklog) {
    pool.create(std::chrono::steady_clock::now(), 20);
    for (usize id = 1; id <= 6; ++id) pool.add(id, false, 0);
    for (usize id = 1; id <= 3; ++id) EXPECT_EQ(pool.take(), id);
    EXPECT_EQ(pool.take(), 0u);
    // The creating threads wait for the listed ones (hold_back_creation).
    pool.add(9, true, 0);
    EXPECT_EQ(pool.take(), 9u);
    EXPECT_EQ(pool.take(), 0u);
    pool.done(1);
    EXPECT_EQ(pool.take(), 4u);
}

TEST_F(D3D12BuildPoolOrder, AfterCreationInBulkTheBacklogHasItsThreadsBack) {
    pool.create(std::chrono::steady_clock::now() - std::chrono::hours(1), 20);
    for (usize id = 1; id <= 5; ++id) {
        pool.add(id, false, 0);
        EXPECT_EQ(pool.take(), id);
    }
}

TEST_F(D3D12BuildPoolOrder, TheBackgroundStartsNothingWhileAFrameWaits) {
    using Order = BuildPoolTestAccess::Order;
    pool.add(1, false, 0);
    pool.add(2, true, 0);
    pool.add(3, Order::New);
    pool.play(std::chrono::steady_clock::now());
    // From when a list binds a pipeline until its compile is done.
    pool.bind(8);
    EXPECT_EQ(pool.take(), 8u);
    EXPECT_EQ(pool.take(), 0u);
    pool.bind(9);
    EXPECT_EQ(pool.take(), 9u) << "urgent ones run side by side";
    pool.done(8);
    EXPECT_EQ(pool.take(), 0u);
    pool.done(9);
    EXPECT_EQ(pool.take_and_finish(), 2u);
    // While a thread waits, or compiles for its draw itself.
    {
        const BuildPoolTestAccess::Pool::FrameWaits waits(frontend.m_build_pool);
        EXPECT_EQ(pool.take(), 0u);
    }
    EXPECT_EQ(pool.take_and_finish(), 3u);
    // While a creation waits, in play.
    pool.add(4, Order::Waited);
    EXPECT_EQ(pool.take(), 4u);
    EXPECT_EQ(pool.take(), 0u);
    pool.done(4);
    // A program that presents nothing loads: the compiles go on side by side.
    pool.frames({}, {});
    pool.bind(5);
    EXPECT_EQ(pool.take(), 5u);
    EXPECT_EQ(pool.take(), 1u);
}

TEST_F(D3D12BuildPoolOrder, TheBackgroundLeavesThreadsForAFrame) {
    for (usize id = 1; id <= 20; ++id) pool.add(id, id % 2 == 0, 0);
    for (int i = 0; i < 8; ++i) EXPECT_NE(pool.take(), 0u);
    EXPECT_EQ(pool.take(), 0u);
    pool.bind(30);
    EXPECT_EQ(pool.take(), 30u);
}

TEST_F(D3D12BuildPoolOrder, TheBacklogTakesTheCoresTheProgramLeaves) {
    // Threads before, idle cores, compiles among the busy ones, most.
    const auto threads = BuildPoolTestAccess::play_threads;
    EXPECT_EQ(threads(2, 6.0, 2, 12), 3u) << "one more at a time";
    EXPECT_EQ(threads(5, 1.6, 5, 12), 5u);
    EXPECT_EQ(threads(6, 0.0, 6, 12), 4u) << "all fewer at once";
    EXPECT_EQ(threads(6, 0.0, 1, 12), 2u) << "two at least";
    EXPECT_EQ(threads(12, 14.0, 0, 12), 12u);
    EXPECT_EQ(threads(4, -1.0, 4, 12), 4u) << "nothing measured";
    ::vitreo::graphics::IdleCores cores;
    EXPECT_LT(cores.take(), 0.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const double idle = cores.take();
    EXPECT_GE(idle, 0.0);
    EXPECT_LE(idle, std::thread::hardware_concurrency());
}

TEST_F(D3D12BuildPoolOrder, PlayIsSteadyFramesAndNoPrecache) {
    using namespace std::chrono_literals;
    const auto t = std::chrono::steady_clock::now();
    EXPECT_FALSE(pool.in_play(t));
    pool.frames(t, t + 1s);
    EXPECT_FALSE(pool.in_play(t + 1s));
    pool.frames(t, t + 10s);
    EXPECT_TRUE(pool.in_play(t + 10s));
    EXPECT_TRUE(pool.in_play(t + 11s)) << "a frame that takes a second is still play";
    EXPECT_FALSE(pool.in_play(t + 14s)) << "no frame for four seconds";
    pool.create(t + 10s, 5);
    EXPECT_TRUE(pool.in_play(t + 10s));
    pool.create(t + 10s, 100);
    EXPECT_FALSE(pool.in_play(t + 10s)) << "pipelines created by the hundred";
    pool.frames(t, t + 14s);
    EXPECT_TRUE(pool.in_play(t + 14s));
}

TEST_F(D3D12BuildPoolOrder, AFrameIsOverdueByWhatTheLastOnesTook) {
    using namespace std::chrono_literals;
    const auto t = std::chrono::steady_clock::now();
    pool.frames(t - 10s, t, 20ms);
    EXPECT_FALSE(pool.overdue(t + 50ms));
    EXPECT_TRUE(pool.overdue(t + 100ms));
    pool.frames(t - 10s, t, 150ms);
    EXPECT_FALSE(pool.overdue(t + 250ms));
    EXPECT_TRUE(pool.overdue(t + 350ms));
    // No frames are due from a program that has not begun to present them.
    pool.frames(t - 1s, t, 20ms);
    EXPECT_FALSE(pool.overdue(t + 100ms));
}

TEST_F(D3D12BuildPoolOrder, WhatACreationWaitsForComesFirst) {
    pool.add(1, false, 0);
    pool.add(2, true, 0);
    pool.add(3, false, 0, true);
    // In play too, whatever the backlog has running.
    EXPECT_EQ(pool.take_and_finish(), 3u);
    EXPECT_TRUE(pool.background_only());
    EXPECT_EQ(pool.take_and_finish(), 2u);
    EXPECT_EQ(pool.take_and_finish(), 1u);
    // A burst of creations waits for a bounded time in all.
    using namespace std::chrono_literals;
    const auto now = std::chrono::steady_clock::now();
    EXPECT_EQ(pool.wait_left(now, 0s), 4s);
    EXPECT_EQ(pool.wait_left(now + 500ms, 3s), 1s);
    EXPECT_LE(pool.wait_left(now + 900ms, 2s), 0s);
    EXPECT_EQ(pool.wait_left(now + 3s, 0s), 4s);
}

TEST_F(D3D12BuildPoolOrder, ACreationNeverHoldsAFrameUp) {
    using namespace std::chrono_literals;
    auto& real = frontend.m_build_pool;
    // The presenting thread does not wait, another one does.
    EXPECT_TRUE(real.creation_waits());
    std::thread([&] {
        real.note_present();
        EXPECT_FALSE(real.creation_waits());
    }).join();
    EXPECT_TRUE(real.creation_waits());
    // One that waits while the next frame is overdue gives up, and those
    // after it do not begin.
    pool.pretend_thread();
    DeferredPipelineBuild never;
    pool.play(std::chrono::steady_clock::now());
    const auto start = std::chrono::steady_clock::now();
    real.finish_at_creation(never);
    const auto waited = std::chrono::steady_clock::now() - start;
    EXPECT_GE(waited, 60ms);
    EXPECT_LT(waited, 1s);
    EXPECT_FALSE(real.creation_waits());
    pool.forget_thread();
}

TEST_F(D3D12BuildPoolOrder, FreeThreadsTakeThePartsOfAnUrgentCompile) {
    // Without threads the caller runs them all.
    std::vector<int> ran(5);
    std::vector<std::function<void()>> parts;
    for (int& count : ran) parts.emplace_back([&count] { ++count; });
    frontend.m_build_pool.run_parts(parts);
    EXPECT_EQ(ran, std::vector<int>(5, 1));
    // With one, two parts that wait for each other both run.
    pool.pretend_thread();
    std::barrier both(2);
    const std::vector<std::function<void()>> pair(2, [&] { both.arrive_and_wait(); });
    std::thread helper([&] { pool.help_with_parts(); });
    frontend.m_build_pool.run_parts(pair);
    helper.join();
    pool.forget_thread();
}

// Threads take parts without the pool's lock, so a worker that has just seen
// one left may find none, with nothing else queued either.
TEST_F(D3D12BuildPoolOrder, PartsThatRunOutMeanwhileLeaveAWorkerWithNothing) {
    pool.start_workers(6);
    std::atomic<u32> ran{0};
    constexpr u32 kCalls = 30'000;
    const auto call = [&] {
        const std::vector<std::function<void()>> parts(
            3, [&] { ran.fetch_add(1, std::memory_order_relaxed); });
        for (u32 i = 0; i < kCalls; ++i) frontend.m_build_pool.run_parts(parts);
    };
    std::thread other(call);
    call();
    other.join();
    EXPECT_EQ(ran.load(), kCalls * 2 * 3);
    frontend.m_build_pool.stop();
}

// Two compiles run and a frame waits: the workers sleep. Then the frames end,
// and nothing else happens: what was held back starts all the same, and with
// it the creation that waits for it.
TEST_F(D3D12BuildPoolOrder, TheEndOfPlayIsNoticedWithoutANotification) {
    using namespace std::chrono_literals;
    pool.add(101, true, 0);
    pool.add(102, true, 0);
    EXPECT_EQ(pool.take(), 101u);
    EXPECT_EQ(pool.take(), 102u);
    const BuildPoolTestAccess::Pool::FrameWaits waits(frontend.m_build_pool);
    const auto now = std::chrono::steady_clock::now();
    pool.frames(now - 20s, now - 2500ms);
    pool.add_finished(200);
    pool.start_workers(3);
    std::this_thread::sleep_for(700ms);
    const auto start = std::chrono::steady_clock::now();
    frontend.m_build_pool.hold_back_creation();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    frontend.m_build_pool.stop();
}

TEST_F(D3D12BuildPoolOrder, AReleasedPipelineIsDestroyedAfterItsCompile) {
    using State = DeferredPipelineBuild::State;
    const auto pipeline = [](State state) {
        auto pso = std::make_unique<PipelineState>();
        pso->deferred = std::make_shared<DeferredPipelineBuild>();
        pso->deferred->state = state;
        pso->deferred->finished = state == State::Done;
        return pso;
    };
    // Not started, or done: at once. A worker then passes over the first.
    auto queued = pipeline(State::Queued);
    const auto never = queued->deferred;
    frontend.m_build_pool.retire(std::move(queued));
    EXPECT_EQ(never->state, State::Done);
    frontend.m_build_pool.retire(pipeline(State::Done));
    EXPECT_EQ(pool.retired(), 0u);
    // Being compiled: the caller does not wait for that.
    auto running = pipeline(State::Running);
    const auto build = running->deferred;
    frontend.m_build_pool.retire(std::move(running));
    pool.destroy_retired();
    EXPECT_EQ(pool.retired(), 1u);
    build->state = State::Done;
    build->finished = true;
    pool.destroy_retired();
    EXPECT_EQ(pool.retired(), 0u);
    // Or only its libraries were (store_libraries): nothing runs it again.
    auto stored = pipeline(State::Running);
    const auto left = stored->deferred;
    frontend.m_build_pool.retire(std::move(stored));
    EXPECT_EQ(pool.retired(), 1u);
    left->state = State::Queued;
    pool.destroy_retired();
    EXPECT_EQ(pool.retired(), 0u);
    EXPECT_EQ(left->state, State::Done);
}

// Metal's cache has no room left for pipelines nobody asked for. The backlog
// then compiles their libraries, which are kept, and no pipeline; the next
// time it compiles nothing at all. What an earlier run drew, what is created
// in play and what a list binds is compiled as ever, and so is one the backlog
// left, at its first use.
TEST_F(D3D12BuildPoolOrder, WithoutRoomTheBacklogOnlyStoresItsLibraries) {
    using namespace std::chrono_literals;
    using State = DeferredPipelineBuild::State;
    using Order = BuildPoolTestAccess::Pool::Order;
    using ::vitreo::graphics::TranslationCache;
    namespace profile = ::vitreo::graphics::compile_profile;
    if (!::vitreo::graphics::MetalDevice::instance().available()) GTEST_SKIP();
    struct Store {
        std::filesystem::path root = std::filesystem::temp_directory_path() /
                                     ("vitreo-backlog-libraries-" + std::to_string(::getpid()));
        Store() { TranslationCache::metal_libraries().reset_for_test(root.string()); }
        ~Store() {
            TranslationCache::metal_libraries().reset_for_test("");
            std::filesystem::remove_all(root);
        }
    } store;
    const std::string salt = std::to_string(profile::now_ns());
    std::vector<std::unique_ptr<PipelineState>> made;
    for (u32 value = 0; value < 6; ++value) {
        auto shader = std::make_shared<CompiledShader>();
        shader->present = true;
        std::string text = "#include <metal_stdlib>\nusing namespace metal;\n// " + salt + "\n";
        // As long as a usual one.
        for (u32 line = 0; line < 1000; ++line) {
            text += "// " + std::to_string((line + 1) * 2654435761u) + " a line of the shader\n";
        }
        text += "kernel void main0(device uint* words [[buffer(2)]]) { words[0] = " +
                std::to_string(value) + "; }\n";
        shader->msl = std::move(text);
        auto pso = std::make_unique<PipelineState>();
        pso->compute = true;
        pso->cs = std::shared_ptr<const CompiledShader>(std::move(shader));
        pso->deferred = std::make_shared<DeferredPipelineBuild>();
        made.push_back(std::move(pso));
    }
    const auto libraries = [] { return profile::snapshot().count[profile::MetalLibrary]; };
    const auto pipelines = [] { return profile::snapshot().count[profile::MetalComputeState]; };
    auto& real = frontend.m_build_pool;
    pool.no_spare_room();
    const u64 libraries_before = libraries();
    const u64 pipelines_before = pipelines();
    real.shader_used(7);
    pool.queue(*made[0], Order::Rest, 7);  // related to a drawn one
    pool.queue(*made[1], Order::Rest);
    pool.queue(*made[2], Order::Rest);
    pool.queue(*made[3], Order::Listed);
    pool.queue(*made[4], Order::New);
    pool.start_workers(2);
    ASSERT_TRUE(pool.drained(60s));
    EXPECT_EQ(libraries(), libraries_before + 5);
    EXPECT_EQ(pipelines(), pipelines_before + 2);
    for (usize i = 0; i < 5; ++i) {
        SCOPED_TRACE(i);
        const bool asked_for = i >= 3;
        EXPECT_EQ(made[i]->deferred->state, asked_for ? State::Done : State::Queued);
        EXPECT_EQ(made[i]->deferred->finished.load(), asked_for);
        EXPECT_EQ(made[i]->compute_pipeline != nullptr, asked_for);
    }

    // As a new process, every time: the backlog runs through and compiles
    // nothing.
    TranslationCache::metal_libraries().flush();
    constexpr u32 kRounds = 50;
    std::chrono::duration<double, std::micro> took{};
    for (u32 round = 0; round < kRounds; ++round) {
        ::vitreo::graphics::forget_compiled_pipelines_for_test();
        const auto start = std::chrono::steady_clock::now();
        for (usize i = 0; i < 3; ++i) {
            made[i]->deferred->start();
            frontend.store_libraries(*made[i], *made[i]->deferred);
        }
        took += std::chrono::steady_clock::now() - start;
    }
    RecordProperty("microseconds_per_item", std::to_string(took.count() / (kRounds * 3)));
    ::vitreo::graphics::forget_compiled_pipelines_for_test();
    for (usize i = 0; i < 3; ++i) pool.queue(*made[i], Order::Rest);
    ASSERT_TRUE(pool.drained(60s));
    for (usize i = 0; i < 3; ++i) EXPECT_EQ(made[i]->deferred->state, State::Queued);
    EXPECT_EQ(libraries(), libraries_before + 5);
    EXPECT_EQ(pipelines(), pipelines_before + 2);

    // The first use compiles the pipeline, from the stored library.
    frontend.ensure_backend_built(*made[0]);
    EXPECT_EQ(made[0]->deferred->state, State::Done);
    EXPECT_NE(made[0]->compute_pipeline, nullptr);
    // So does a list that binds one.
    made[1]->used = true;
    ASSERT_TRUE(real.prioritize(made[1]->deferred, made[1].get()));
    {
        std::unique_lock lock(made[1]->deferred->mutex);
        made[1]->deferred->wait_done(lock);
    }
    EXPECT_NE(made[1]->compute_pipeline, nullptr);
    EXPECT_EQ(libraries(), libraries_before + 5);
    EXPECT_EQ(pipelines(), pipelines_before + 4);
    // Bound while its libraries were compiled: the same thread goes on.
    made[5]->deferred->start();
    made[5]->used = true;
    frontend.store_libraries(*made[5], *made[5]->deferred);
    EXPECT_EQ(made[5]->deferred->state, State::Done);
    EXPECT_NE(made[5]->compute_pipeline, nullptr);
    // One that is never used goes as it is.
    const auto never = made[2]->deferred;
    made[2].reset();
    EXPECT_EQ(never->state, State::Done);
    real.stop();
}

}  // namespace
}  // namespace vitreo::winapi
