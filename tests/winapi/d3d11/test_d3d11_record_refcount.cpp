// SPDX-License-Identifier: LGPL-2.1-only
//
// D3D11Manager record reference counts (winapi/graphics/d3d11/
// d3d11_record_header.hpp).
//
// Sources: COM AddRef/Release are callable from any thread (Learn,
// "Introduction to Multithreading in Direct3D 11", § Multithreading and
// DXGI: "the only DXGI functions that are safe are AddRef, Release, and
// QueryInterface"), and "destruction of objects will also be re-entrant"
// (D3D11.3 functional spec §6.2). Learn, IUnknown::Release: the return value
// is the new reference count, and the object frees itself when it reaches
// zero. So concurrent counts are exact and an object dies exactly once.

#include <gtest/gtest.h>

#include "winapi/graphics/d3d11/d3d11_record_header.hpp"

#include <array>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace vitreo::winapi::d3d11_test {
namespace {

using d3d11::DeviceRefCounts;
using d3d11::RecordHeader;

constexpr u32 kThreads = 8;
constexpr u32 kIterations = 1'000'000;

template <typename F>
void run_together(F&& body) {
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (u32 t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            while (!go.load(std::memory_order_acquire)) {}
            body(t);
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& thread : threads) thread.join();
}

// Eight threads x 1e6 AddRef/Release pairs (internal and public, the
// retain_child / release_child transitions) on one record whose creator
// still holds it: the counts end where they began and no Release in the
// storm ever reaches 0 (no early destruction).
TEST(ChildRefcount, ConcurrentRetainReleaseIsExact) {
    RecordHeader record;
    std::atomic<u32> early_zero{0};
    std::atomic<u32> refused{0};
    run_together([&](u32) {
        for (u32 i = 0; i < kIterations; ++i) {
            (void)record.ref_count.retain();
            (void)record.public_refs.retain();
            const std::optional<u32> pub = record.public_refs.release_if_held();
            const std::optional<u32> all = record.ref_count.release_if_held();
            if (!pub || !all) refused.fetch_add(1, std::memory_order_relaxed);
            if ((pub && *pub == 0) || (all && *all == 0)) {
                early_zero.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    EXPECT_EQ(record.ref_count.load(), 1u);
    EXPECT_EQ(record.public_refs.load(), 1u);
    EXPECT_EQ(early_zero.load(), 0u);
    EXPECT_EQ(refused.load(), 0u);
}

// The final Release destroys exactly once, on the thread whose decrement
// made the 1 -> 0 transition; a Release past zero (the application's bug)
// is refused and leaves the count at 0 instead of wrapping.
TEST(ChildRefcount, ConcurrentFinalReleaseDestroysOnce) {
    RecordHeader record;
    record.ref_count.initialize(kThreads * kIterations);
    std::array<u32, kThreads> destroyed_by{};
    std::atomic<u32> refused{0};
    run_together([&](u32 t) {
        for (u32 i = 0; i < kIterations + 1; ++i) {
            const std::optional<u32> count = record.ref_count.release_if_held();
            if (!count) {
                refused.fetch_add(1, std::memory_order_relaxed);
            } else if (*count == 0) {
                ++destroyed_by[t];
            }
        }
    });
    u32 destroyed = 0;
    for (const u32 d : destroyed_by) destroyed += d;
    EXPECT_EQ(destroyed, 1u) << "destruction runs exactly once";
    EXPECT_EQ(refused.load(), kThreads) << "every Release past zero refused";
    EXPECT_EQ(record.ref_count.load(), 0u) << "never below zero";
    EXPECT_FALSE(record.ref_count.release_if_held().has_value());
}

// A copy (records are copied into and out of their maps) carries the count.
TEST(ChildRefcount, RecordCopyCarriesTheCounts) {
    RecordHeader record;
    (void)record.ref_count.retain();
    record.public_refs.initialize(0);
    const RecordHeader copy = record;
    EXPECT_EQ(copy.ref_count.load(), 2u);
    EXPECT_EQ(copy.public_refs.load(), 0u);
}

// The device's two counts (measured, d3d11_a12_refmodel_probe [ctx]: the
// immediate context's 0 -> 1 takes the device count 1 -> 2, its 1 -> 0 takes
// it back, a second context reference adds none) as one atomic word.
TEST(ChildRefcount, DeviceCountsFollowTheContextRule) {
    DeviceRefCounts counts;
    EXPECT_EQ(counts.retain_device(), 1u);
    EXPECT_EQ(counts.retain_context(), 1u);
    EXPECT_EQ(counts.device(), 2u);
    EXPECT_EQ(counts.retain_context(), 2u);
    EXPECT_EQ(counts.device(), 2u) << "a second context reference adds none";
    EXPECT_EQ(counts.release_context(), std::optional<u32>{1u});
    EXPECT_EQ(counts.device(), 2u);
    EXPECT_EQ(counts.release_context(), std::optional<u32>{0u});
    EXPECT_EQ(counts.device(), 1u);
    EXPECT_FALSE(counts.release_context().has_value()) << "past zero refused";
    EXPECT_FALSE(counts.try_mark_dying()) << "the device is still held";
    EXPECT_EQ(counts.release_device(), std::optional<u32>{0u});
    EXPECT_FALSE(counts.release_device().has_value()) << "past zero refused";
    EXPECT_TRUE(counts.try_mark_dying());
    EXPECT_FALSE(counts.try_mark_dying()) << "the claim is one-shot";
    EXPECT_EQ(counts.retain_device(), 0u) << "a dying device answers 0";
    EXPECT_EQ(counts.retain_context(), 0u);
}

// Concurrent AddRef/Release on the device and context facets keep both
// counts exact; then racing destruction claims succeed exactly once.
TEST(ChildRefcount, ConcurrentDeviceCountsAndOneShotDestroy) {
    DeviceRefCounts counts;
    (void)counts.retain_device();
    run_together([&](u32 t) {
        for (u32 i = 0; i < kIterations / 4; ++i) {
            if (t % 2 == 0) {
                (void)counts.retain_context();
                (void)counts.release_context();
            } else {
                (void)counts.retain_device();
                (void)counts.release_device();
            }
        }
    });
    EXPECT_EQ(counts.device(), 1u);
    EXPECT_EQ(counts.context(), 0u);
    ASSERT_EQ(counts.release_device(), std::optional<u32>{0u});
    std::atomic<u32> claims{0};
    run_together([&](u32) {
        if (counts.try_mark_dying()) {
            claims.fetch_add(1, std::memory_order_relaxed);
        }
    });
    EXPECT_EQ(claims.load(), 1u);
}

} // namespace
} // namespace vitreo::winapi::d3d11_test
