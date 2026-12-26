// SPDX-License-Identifier: LGPL-2.1-only
//
// RecordingArena (d3d12_internal.hpp): the side storage a Recording keeps
// for root constants, vertex-buffer views and barrier textures. Spans handed
// out stay valid while more is appended; clear() keeps the chunks (a pooled
// Recording records without allocating) and releases what non-trivial
// elements hold.

#include <gtest/gtest.h>

#include "winapi/graphics/d3d12/d3d12_internal.hpp"

#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::winapi::d3d12;

TEST(D3D12RecordingArena, SpansStayValidWhileTheArenaGrows) {
    RecordingArena<u32> arena;
    std::vector<std::span<const u32>> spans;
    u32 next = 0;
    for (u32 call = 0; call < 2000; ++call) {
        const usize n = 1 + call % 64;
        u32* at = arena.allocate(n);
        for (usize i = 0; i < n; ++i) at[i] = next++;
        spans.emplace_back(at, n);
    }
    // One big request larger than a chunk, between small ones.
    u32* big = arena.allocate(10000);
    for (usize i = 0; i < 10000; ++i) big[i] = 0xB16u;
    u32 expect = 0;
    for (const auto& span : spans) {
        for (const u32 value : span) EXPECT_EQ(value, expect++);
    }
    EXPECT_EQ(arena.allocate(0), nullptr);
}

TEST(D3D12RecordingArena, ClearKeepsTheChunksAndReusesThem) {
    RecordingArena<VertexBufferView> arena;
    for (u32 call = 0; call < 500; ++call) (void)arena.allocate(3);
    const usize reserved = arena.capacity_bytes();
    EXPECT_GT(reserved, 0u);
    for (u32 round = 0; round < 10; ++round) {
        arena.clear();
        EXPECT_EQ(arena.capacity_bytes(), reserved) << round;
        for (u32 call = 0; call < 500; ++call) (void)arena.allocate(3);
        EXPECT_EQ(arena.capacity_bytes(), reserved) << round;
    }
    // A much smaller use trims to four times what it needed.
    arena.clear();
    (void)arena.allocate(1);
    arena.clear();
    EXPECT_LT(arena.capacity_bytes(), reserved);
    EXPECT_GT(arena.capacity_bytes(), 0u);
}

TEST(D3D12RecordingArena, ClearReleasesWhatNonTrivialElementsHold) {
    RecordingArena<std::weak_ptr<int>> arena;
    auto owner = std::make_shared<int>(7);
    const std::vector<std::weak_ptr<int>> weak(5, owner);
    const auto span = arena.append(weak.begin(), weak.size());
    ASSERT_EQ(span.size(), 5u);
    for (const auto& w : span) EXPECT_EQ(*w.lock(), 7);
    EXPECT_EQ(owner.use_count(), 1);
    std::weak_ptr<int> probe = owner;
    owner.reset();
    EXPECT_TRUE(probe.expired());
    // The arena's weak references are dropped by clear(); the control block
    // goes with the last of them (only `probe` is left).
    arena.clear();
    for (usize i = 0; i < 5; ++i) {
        const auto again = arena.allocate(1);
        EXPECT_TRUE(again->expired());
        EXPECT_EQ(again->use_count(), 0);
    }
}

TEST(D3D12CommandStore, CommandsKeepTheirAddressAndOrderWhileTheListGrows) {
    CommandStore store;
    std::vector<const Command*> at;
    for (u32 i = 0; i < 5000; ++i) {
        at.push_back(&store.emplace_back(cmd::SetTopology{i}));
    }
    ASSERT_EQ(store.size(), 5000u);
    u32 expect = 0;
    for (const Command& command : store) {
        EXPECT_EQ(&command, at[expect]);
        EXPECT_EQ(std::get<cmd::SetTopology>(command).topology, expect++);
    }
    EXPECT_EQ(expect, 5000u);
}

TEST(D3D12CommandStore, ClearDestroysTheCommandsAndGivesTheMemoryBack) {
    auto bundle = std::make_shared<const Recording>();
    CommandStore store;
    for (u32 i = 0; i < 200; ++i) store.emplace_back(cmd::ExecuteBundle{bundle});
    EXPECT_EQ(bundle.use_count(), 201);
    store.clear();
    EXPECT_EQ(bundle.use_count(), 1);
    EXPECT_EQ(store.size(), 0u);
    EXPECT_EQ(store.capacity_bytes(), 0u);
}

// An app that keeps many command allocators, each of which has once recorded
// a long list: what the finished lists used is shared, not kept per allocator.
TEST(D3D12CommandStore, FinishedListsOfManyAllocatorsShareOneBoundedFreeList) {
    std::vector<std::shared_ptr<RecordingPool>> pools;
    for (u32 allocator = 0; allocator < 300; ++allocator) {
        pools.push_back(std::make_shared<RecordingPool>());
        auto recording = take_recording(pools.back());
        for (u32 i = 0; i < 3000; ++i) recording->commands.emplace_back(cmd::SetTopology{i});
        EXPECT_LE(recording->commands.capacity_bytes(), 3100u * sizeof(Command));
        const Recording* const storage = recording.get();
        recording.reset();  // the last reference: the list has executed
        ASSERT_EQ(pools.back()->free.size(), 1u);
        EXPECT_EQ(storage->commands.capacity_bytes(), 0u);
    }
    EXPECT_LE(CommandStore::idle_bytes(), CommandStore::kIdleBytes);
    for (const auto& pool : pools) close_recording_pool(*pool);
}
