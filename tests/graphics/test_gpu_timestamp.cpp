// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_gpu_timestamp.cpp
/// @brief GpuTimestamp: a point in the command stream that reports when the
///        GPU finished the work recorded before it.
///
/// D3D11 EVENT and TIMESTAMP queries are answered from these points. Stamping
/// the host clock when the guest called End measured command RECORDING, not
/// GPU execution, and gave UE's GPU benchmark a result ~100x too slow. The
/// properties that matter: recording does not submit, a point becomes ready
/// only after a flush, and the times are ordered and inside the host-clock
/// window (GPUEndTime is on the CACurrentMediaTime / mach_absolute_time clock).

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_timestamp_samples.hpp"

#include <mach/mach_time.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

using namespace vitreo::graphics;

namespace {

vitreo::u64 host_now_ns() {
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    return mach_absolute_time() * timebase.numer / timebase.denom;
}

bool wait_ready(const GpuTimestamp& point) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!point.ready()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace

TEST(GpuTimestamp, PointsBecomeReadyAfterFlushInOrderOnTheHostClock) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    device.flush();

    const vitreo::u64 before = host_now_ns();
    const auto first = device.record_timestamp();
    const auto second = device.record_timestamp();
    ASSERT_TRUE(first && second);

    // Recording alone submits nothing: GetData must flush to make progress.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_FALSE(first->ready()) << "a recorded point was submitted without a "
                                    "flush";

    device.flush();
    ASSERT_TRUE(wait_ready(*first));
    ASSERT_TRUE(wait_ready(*second));
    const vitreo::u64 after = host_now_ns();

    EXPECT_LE(before, first->gpu_time_ns());
    EXPECT_LE(first->gpu_time_ns(), second->gpu_time_ns());
    EXPECT_LE(second->gpu_time_ns(), after);
}

// Learn, "Timing": a TIMESTAMP query reports when the GPU has finished all
// work recorded before it. Apple GPUs sample counters only at stage
// boundaries, so a point used to end the open pass and commit its command
// buffer. Once the device samples encoder ends (metal_timestamp_samples.hpp),
// a point recorded after GPU work binds to that work's end instead: no
// split, the same ordering, and a time inside the host-clock window.
TEST(GpuTimestamp, PointsAfterWorkBindToItsEndWithoutASplit) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendBufferDesc bd{};
    bd.byte_width = 1u << 20;
    const std::vector<vitreo::u8> zeros(bd.byte_width, 0);
    auto a = device.create_buffer(bd, zeros.data());
    auto b = device.create_buffer(bd, zeros.data());
    ASSERT_TRUE(a && b);
    device.flush();

    const vitreo::u64 before = host_now_ns();
    // The first point turns sampling on; it may still split.
    const auto first = device.record_timestamp();
    ASSERT_TRUE(first);
    // The worker encodes it (and counts its split) asynchronously.
    device.flush();
    ASSERT_TRUE(wait_ready(*first));
    const auto counts0 = timestamp_samples::counts();
    std::vector<std::shared_ptr<GpuTimestamp>> points;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(device.copy_buffer_region(b.get(), 0, a.get(), 0, bd.byte_width));
        points.push_back(device.record_timestamp());
        ASSERT_TRUE(points.back());
    }
    device.flush();
    ASSERT_TRUE(wait_ready(*first));
    for (const auto& point : points) ASSERT_TRUE(wait_ready(*point));
    const vitreo::u64 after = host_now_ns();
    const auto counts1 = timestamp_samples::counts();

    const bool sampling = timestamp_samples::active();
    if (sampling) {
        EXPECT_EQ(counts1.sampled - counts0.sampled, points.size())
            << "a point after sampled work split its pass instead of binding";
        EXPECT_EQ(counts1.split, counts0.split);
    }
    vitreo::u64 previous = first->gpu_time_ns();
    EXPECT_LE(before, previous);
    for (const auto& point : points) {
        EXPECT_LE(previous, point->gpu_time_ns()) << "points out of record order";
        previous = point->gpu_time_ns();
    }
    EXPECT_LE(previous, after);
}

// Only the encoders a later point of the list needs sample their ends. A
// point after the list's last work reads the command buffer's.
TEST(GpuTimestamp, EncodersNoLaterPointNeedsAreNotSampled) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendBufferDesc bd{};
    bd.byte_width = 1u << 20;
    const std::vector<vitreo::u8> zeros(bd.byte_width, 0);
    auto a = device.create_buffer(bd, zeros.data());
    auto b = device.create_buffer(bd, zeros.data());
    ASSERT_TRUE(a && b);
    const auto first = device.record_timestamp();  // sampling on
    ASSERT_TRUE(first);
    device.flush();
    ASSERT_TRUE(wait_ready(*first));
    if (!timestamp_samples::active()) GTEST_SKIP() << "the device samples no stage boundary";

    const auto copy = [&] { ASSERT_TRUE(device.copy_buffer_region(b.get(), 0, a.get(), 0, bd.byte_width)); };
    vitreo::u64 previous = first->gpu_time_ns();
    // A list's points, and how many of its copies sample.
    const auto check = [&](const std::vector<std::shared_ptr<GpuTimestamp>>& points, vitreo::u64 encoders,
                           const timestamp_samples::Counts& start) {
        device.flush();
        for (const auto& point : points) {
            ASSERT_TRUE(point && wait_ready(*point));
            EXPECT_LE(previous, point->gpu_time_ns());
            previous = point->gpu_time_ns();
        }
        EXPECT_LE(previous, host_now_ns());
        const auto counts = timestamp_samples::counts();
        EXPECT_EQ(counts.encoders - start.encoders, encoders);
        EXPECT_EQ(counts.split, start.split);
        EXPECT_EQ(counts.sampled - start.sampled, points.size());
    };
    {
        SCOPED_TRACE("only points at the end");
        const auto start = timestamp_samples::counts();
        copy();
        const auto one = device.record_timestamp(), two = device.record_timestamp();
        check({one, two}, 0, start);
        EXPECT_LT(first->gpu_time_ns(), one->gpu_time_ns());
    }
    {
        SCOPED_TRACE("one between, one at the end");
        const auto start = timestamp_samples::counts();
        copy();
        const auto one = device.record_timestamp();
        copy();
        const auto two = device.record_timestamp();
        check({one, two}, 1, start);
    }
    {
        SCOPED_TRACE("no point after the last work");
        const auto start = timestamp_samples::counts();
        copy();
        device.flush();
        const auto last = device.record_timestamp();
        device.flush();
        ASSERT_TRUE(last && wait_ready(*last));
        EXPECT_LE(previous, last->gpu_time_ns());
        EXPECT_EQ(timestamp_samples::counts().encoders, start.encoders);
    }
}

// A point with no sampled work before it in its command buffer -- the first
// thing recorded after a flush -- cannot bind, and still reports a time after
// the work of the earlier command buffers.
TEST(GpuTimestamp, PointAtTheStartOfACommandBufferFollowsEarlierWork) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendBufferDesc bd{};
    bd.byte_width = 1u << 20;
    const std::vector<vitreo::u8> zeros(bd.byte_width, 0);
    auto a = device.create_buffer(bd, zeros.data());
    auto b = device.create_buffer(bd, zeros.data());
    ASSERT_TRUE(a && b);
    (void)device.record_timestamp();  // sampling on
    ASSERT_TRUE(device.copy_buffer_region(b.get(), 0, a.get(), 0, bd.byte_width));
    const auto after_copy = device.record_timestamp();
    device.flush();
    const auto opening = device.record_timestamp();
    device.flush();
    ASSERT_TRUE(after_copy && opening);
    ASSERT_TRUE(wait_ready(*after_copy));
    ASSERT_TRUE(wait_ready(*opening));
    EXPECT_LE(after_copy->gpu_time_ns(), opening->gpu_time_ns());
}
