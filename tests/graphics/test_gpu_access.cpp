// SPDX-License-Identifier: LGPL-2.1-only
//
// graphics/contracts/gpu_access.hpp: where the GPU last wrote a resource, and
// what recorded work says it reaches.

#include <gtest/gtest.h>

#include "graphics/contracts/gpu_access.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u64 at(u64 queue, u64 sequence) { return queue << GpuWriteMark::kQueueShift | sequence; }

std::vector<const GpuWriteMark*> reads_of(const GpuAccess& access) {
    std::vector<const GpuWriteMark*> marks;
    access.each_read([&](const GpuWriteMark& mark) { marks.push_back(&mark); });
    return marks;
}

std::vector<const GpuWriteMark*> writes_of(const GpuAccess& access) {
    std::vector<const GpuWriteMark*> marks;
    access.each_write([&](const GpuWriteMark& mark) { marks.push_back(&mark); });
    return marks;
}

TEST(GpuWriteMark, KeepsTheLastWriteOfEachStage) {
    GpuWriteMark mark;
    mark.wrote_fragment(at(1, 5));
    mark.wrote_compute(at(1, 7));
    mark.wrote_fragment(at(1, 9));
    EXPECT_EQ(mark.fragment.load(), at(1, 9));
    EXPECT_EQ(mark.compute.load(), at(1, 7));
    EXPECT_FALSE(mark.several_queues.load());
}

// Another queue's position in place of this one's hides when this one wrote.
TEST(GpuWriteMark, SaysThatSeveralQueuesWroteAndGoesOnSayingSo) {
    for (const bool fragment : {false, true}) {
        GpuWriteMark mark;
        const auto wrote = [&](u64 position) {
            if (fragment) mark.wrote_fragment(position);
            else mark.wrote_compute(position);
        };
        wrote(at(1, 5));
        EXPECT_FALSE(mark.several_queues.load());
        wrote(at(2, 5));
        EXPECT_TRUE(mark.several_queues.load());
        wrote(at(2, 6));
        EXPECT_TRUE(mark.several_queues.load());
    }
}

// Whatever the order two queues write in, one of them sees the other's.
TEST(GpuWriteMark, NoticesQueuesThatWriteAtTheSameTime) {
    for (u32 round = 0; round < 200; ++round) {
        GpuWriteMark mark;
        const auto write = [&](u64 queue) {
            for (u64 k = 1; k <= 20; ++k) mark.wrote_compute(at(queue, k));
        };
        std::thread other(write, 2);
        write(1);
        other.join();
        ASSERT_TRUE(mark.several_queues.load());
    }
}

TEST(GpuWriteMark, ANewResourceGetsAMarkOfItsOwn) {
    std::vector<GpuWriteMark*> marks;
    for (u32 k = 0; k < 1000; ++k) marks.push_back(next_gpu_write_mark());
    std::sort(marks.begin(), marks.end());
    EXPECT_EQ(std::adjacent_find(marks.begin(), marks.end()), marks.end());
    EXPECT_NE(marks.front(), nullptr);
}

TEST(GpuAccess, NamesEachMarkOnce) {
    GpuAccess access;
    std::array<GpuWriteMark, 4> marks;
    for (u32 round = 0; round < 3; ++round) {
        for (const usize k : {2u, 0u, 1u}) access.read(&marks[k]);
        access.write(&marks[3]);
        access.attach(&marks[1]);
    }
    EXPECT_EQ(reads_of(access), (std::vector<const GpuWriteMark*>{&marks[0], &marks[1], &marks[2]}));
    // Attachments are written too.
    EXPECT_EQ(writes_of(access), (std::vector<const GpuWriteMark*>{&marks[3], &marks[1]}));
    EXPECT_TRUE(access.attaches(marks[1]));
    EXPECT_FALSE(access.attaches(marks[3]));
    EXPECT_FALSE(access.reads_anything());
    EXPECT_FALSE(access.writes_anything());
    access.read_anything();
    EXPECT_TRUE(access.reads_anything());
    EXPECT_FALSE(access.writes_anything());
    access.write_anything();
    EXPECT_TRUE(access.writes_anything());
}

// The encoder looks while the recording thread still adds.
TEST(GpuAccess, IsReadWhileItGrows) {
    GpuAccess access;
    std::vector<GpuWriteMark> marks(5000);
    std::thread adds([&] {
        for (GpuWriteMark& mark : marks) access.read(&mark);
    });
    usize seen = 0;
    bool in_order = true;
    while (in_order && seen < marks.size()) {
        const std::vector<const GpuWriteMark*> now = reads_of(access);
        in_order = now.size() >= seen && std::is_sorted(now.begin(), now.end());
        seen = now.size();
    }
    adds.join();
    EXPECT_TRUE(in_order);
}

TEST(GpuAccessScope, CoversItsThreadUntilItEnds) {
    const auto outer = std::make_shared<const GpuAccess>(), inner = std::make_shared<const GpuAccess>();
    EXPECT_EQ(GpuAccessScope::current(), nullptr);
    {
        const GpuAccessScope first(outer);
        EXPECT_EQ(GpuAccessScope::current(), outer);
        {
            const GpuAccessScope second(inner);
            EXPECT_EQ(GpuAccessScope::current(), inner);
            const GpuAccessScope unknown(nullptr);
            EXPECT_EQ(GpuAccessScope::current(), nullptr);
        }
        EXPECT_EQ(GpuAccessScope::current(), outer);
        std::shared_ptr<const GpuAccess> elsewhere = outer;
        std::thread([&] { elsewhere = GpuAccessScope::current(); }).join();
        EXPECT_EQ(elsewhere, nullptr);
    }
    EXPECT_EQ(GpuAccessScope::current(), nullptr);
}

}  // namespace
