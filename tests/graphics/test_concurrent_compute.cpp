// SPDX-License-Identifier: LGPL-2.1-only
//
// Explicitly ordered dispatches (BackendDispatchCall::explicit_ordering,
// D3D12) run in a concurrent compute encoder: two of them with no barrier
// between them may overlap, as D3D12 allows (Learn, "Using resource
// barriers"). What must still hold:
//
//  - a chain of explicit dispatches, each reading what the one before wrote,
//    with GraphicsBackendDevice::ordering_barrier between them (D3D12's UAV
//    or transition barrier), produces exactly the chained result;
//  - the same chain without explicit ordering (D3D11, internal kernels)
//    needs no barrier and also produces it;
//  - an explicit dispatch next to an implicitly ordered one is ordered;
//  - Vulkan's barrier (GraphicsBackendDevice::stage_barrier) orders them the
//    same way, an indirect dispatch included, and also orders the encoders of
//    a stage-ordered heap, which Metal tracks no hazards of;
//  - dispatches of one BackendDispatchCall::independent_group may overlap, and
//    each is ordered against every dispatch outside of the group.
//
// 64K threads per stage, eight stages: a missing barrier lets a stage read
// words the one before has not written yet.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kWords = 64u * 1024u;
constexpr u32 kStages = 8;

class ConcurrentComputeTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        // stage: out[i] = in[i] * 3 + i, burning some ALU first so the
        // dispatches are long enough to overlap.
        const std::string msl =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void main0(const device uint* in [[buffer(" +
            std::to_string(BACKEND_SRV_BUFFER_BASE) + ")]],\n"
            "    device uint* out [[buffer(" + std::to_string(BACKEND_UAV_BUFFER_BASE) + ")]],\n"
            "    uint3 id [[thread_position_in_grid]]) {\n"
            "    float f = float(id.x);\n"
            "    for (int k = 0; k < 64; ++k) f = fma(f, 1.0001f, 0.5f);\n"
            "    out[id.x] = in[id.x] * 3u + id.x + (f < 0.0f ? 1u : 0u);\n}\n";
        BackendComputePipelineDesc pd{};
        pd.compute_entry_point = "main0";
        pd.compute_shader_msl = msl;
        pd.cache_key = 0xC0C0C0DEu;
        stage = MetalDevice::instance().create_compute_pipeline(pd);
        ASSERT_TRUE(stage && stage->valid());
        for (auto& b : buffers) {
            BackendBufferDesc bd{};
            bd.byte_width = kWords * 4;
            bd.shader_resource = true;
            bd.unordered_access = true;
            std::vector<u32> zeros(kWords, 1u);
            b = MetalDevice::instance().create_buffer(bd, zeros.data());
            ASSERT_TRUE(b && b->valid());
        }
    }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }

    void dispatch(u32 from, u32 to, bool explicit_ordering, const BackendBuffer* arguments = nullptr) {
        BackendDispatchCall call{};
        call.pipeline = stage.get();
        call.group_count_x = kWords / 64u;
        call.group_count_y = call.group_count_z = 1;
        call.threads_per_group_x = 64;
        call.buffers[BACKEND_SRV_BUFFER_BASE] = buffers[from].get();
        call.buffers[BACKEND_UAV_BUFFER_BASE] = buffers[to].get();
        call.explicit_ordering = explicit_ordering;
        if (arguments != nullptr) {
            call.indirect = {arguments, 0};
            call.indirect_ordered_by_barriers = true;
        }
        ASSERT_TRUE(device().dispatch(call));
    }

    /// buffers[1] after kStages stages ping-ponging 0 -> 1 -> 0 ...
    std::vector<u32> result() {
        BackendHeapDesc hd{};
        hd.size = kWords * 4;
        hd.cpu_visible = hd.buffers_only = true;
        auto download = device().create_heap(hd);
        EXPECT_TRUE(download && download->host_pointer());
        if (!download) return {};
        EXPECT_TRUE(device().copy_buffer_region(download->buffer(), 0, buffers[kStages % 2].get(), 0,
                                                kWords * 4));
        EXPECT_TRUE(device().wait_idle());
        std::vector<u32> out(kWords);
        std::memcpy(out.data(), download->host_pointer(), kWords * 4);
        return out;
    }

    static u32 expected(u32 i) {
        u32 v = 1u;
        for (u32 s = 0; s < kStages; ++s) v = v * 3u + i;
        return v;
    }

    static u32 mismatches(const std::vector<u32>& words) {
        if (words.size() != kWords) return kWords;
        u32 bad = 0;
        for (u32 i = 0; i < kWords; ++i) bad += words[i] != expected(i);
        return bad;
    }

    std::unique_ptr<BackendComputePipeline> stage;
    std::unique_ptr<BackendBuffer> buffers[2];
};

TEST_F(ConcurrentComputeTest, ExplicitDispatchesHonourOrderingBarriers) {
    const u64 before = MetalSubmitQueue::instance().concurrent_compute_encoders();
    for (u32 s = 0; s < kStages; ++s) {
        if (s != 0) device().ordering_barrier();
        dispatch(s % 2, (s + 1) % 2, true);
    }
    EXPECT_EQ(mismatches(result()), 0u);
    EXPECT_GE(MetalSubmitQueue::instance().concurrent_compute_encoders() - before, 1u);
}

TEST_F(ConcurrentComputeTest, ImplicitlyOrderedDispatchesNeedNoBarrier) {
    for (u32 s = 0; s < kStages; ++s) dispatch(s % 2, (s + 1) % 2, false);
    EXPECT_EQ(mismatches(result()), 0u);
}

TEST_F(ConcurrentComputeTest, AnExplicitDispatchNextToAnImplicitOneIsOrdered) {
    for (u32 s = 0; s < kStages; ++s) dispatch(s % 2, (s + 1) % 2, s % 2 == 0);
    EXPECT_EQ(mismatches(result()), 0u);
}

// Each stage in four dispatches of a quarter each, with one group number: one
// barrier between two stages, none inside of one.
TEST_F(ConcurrentComputeTest, IndependentGroupsAreOrderedAgainstOneAnother) {
    auto& stream = MetalSubmitQueue::instance();
    ASSERT_TRUE(device().wait_idle());
    const u64 encoders = stream.concurrent_compute_encoders();
    const u64 barriers = stream.dispatch_barriers();
    constexpr u32 kParts = 4;
    constexpr u32 kPart = kWords / kParts;
    for (u32 s = 0; s < kStages; ++s) {
        for (u32 part = 0; part < kParts; ++part) {
            BackendDispatchCall call{};
            call.pipeline = stage.get();
            call.group_count_x = kPart / 64u;
            call.group_count_y = call.group_count_z = 1;
            call.threads_per_group_x = 64;
            call.buffers[BACKEND_SRV_BUFFER_BASE] = buffers[s % 2].get();
            call.buffer_offsets[BACKEND_SRV_BUFFER_BASE] = part * kPart * 4u;
            call.buffers[BACKEND_UAV_BUFFER_BASE] = buffers[(s + 1) % 2].get();
            call.buffer_offsets[BACKEND_UAV_BUFFER_BASE] = part * kPart * 4u;
            call.independent_group = s + 1;
            ASSERT_TRUE(device().dispatch(call));
        }
    }
    const std::vector<u32> words = result();
    ASSERT_EQ(words.size(), kWords);
    u32 bad = 0;
    for (u32 i = 0; i < kWords; ++i) bad += words[i] != expected(i % kPart);
    EXPECT_EQ(bad, 0u);
    EXPECT_EQ(stream.concurrent_compute_encoders() - encoders, 1u);
    EXPECT_EQ(stream.dispatch_barriers() - barriers, u64{kStages - 1});
}

TEST_F(ConcurrentComputeTest, StageBarriersOrderDispatches) {
    constexpr u32 compute = GraphicsBackendDevice::kStageCompute;
    const u64 before = MetalSubmitQueue::instance().concurrent_compute_encoders();
    for (u32 s = 0; s < kStages; ++s) {
        if (s != 0) device().stage_barrier(compute, compute);
        dispatch(s % 2, (s + 1) % 2, true);
    }
    EXPECT_EQ(mismatches(result()), 0u);
    EXPECT_GE(MetalSubmitQueue::instance().concurrent_compute_encoders() - before, 1u);
}

TEST_F(ConcurrentComputeTest, IndirectDispatchesOrderedByBarriersOverlapUntilOne) {
    constexpr u32 compute = GraphicsBackendDevice::kStageCompute;
    BackendHeapDesc hd{};
    hd.size = 64 * 1024;
    hd.cpu_visible = hd.buffers_only = true;
    auto arguments = device().create_heap(hd);
    ASSERT_TRUE(arguments && arguments->host_pointer());
    const u32 groups[3] = {kWords / 64u, 1, 1};
    std::memcpy(arguments->host_pointer(), groups, sizeof(groups));
    const u64 before = MetalSubmitQueue::instance().concurrent_compute_encoders();
    for (u32 s = 0; s < kStages; ++s) {
        if (s != 0) device().stage_barrier(compute, compute);
        dispatch(s % 2, (s + 1) % 2, true, arguments->buffer());
    }
    EXPECT_EQ(mismatches(result()), 0u);
    EXPECT_GE(MetalSubmitQueue::instance().concurrent_compute_encoders() - before, 1u);
}

// The buffers live in heaps Metal does not track. Copies too large to fold
// into the compute encoder put every stage in an encoder of its own, so only
// the fences stage_barrier makes order them.
TEST_F(ConcurrentComputeTest, StageBarriersOrderTheEncodersOfAnUntrackedHeap) {
    constexpr u32 compute = GraphicsBackendDevice::kStageCompute;
    constexpr u32 fragment = GraphicsBackendDevice::kStageFragment;
    std::unique_ptr<BackendHeap> heaps[2];
    for (auto& heap : heaps) {
        BackendHeapDesc hd{};
        hd.size = kWords * 4;
        hd.stage_ordering = true;
        heap = device().create_heap(hd);
        ASSERT_TRUE(heap && heap->valid());
    }
    for (u32 round = 0; round < 8; ++round) {
        std::vector<u32> ones(kWords, 1u);
        ASSERT_TRUE(buffers[0]->update(0, ones.data(), kWords * 4));
        for (u32 s = 0; s < kStages; ++s) {
            dispatch(s % 2, (s + 1) % 2, true);
            // Through both heaps and back: written, waited for, read.
            BackendBuffer* const written = buffers[(s + 1) % 2].get();
            device().stage_barrier(compute, compute);
            ASSERT_TRUE(device().copy_buffer_region(heaps[0]->buffer(), 0, written, 0, kWords * 4));
            // A chain with no work between its links still orders the ends.
            device().stage_barrier(compute, fragment);
            device().stage_barrier(fragment, compute);
            ASSERT_TRUE(device().copy_buffer_region(heaps[1]->buffer(), 0, heaps[0]->buffer(), 0, kWords * 4));
            device().stage_barrier(compute, compute);
            ASSERT_TRUE(device().copy_buffer_region(written, 0, heaps[1]->buffer(), 0, kWords * 4));
            device().stage_barrier(compute, compute);
        }
        EXPECT_EQ(mismatches(result()), 0u) << "round " << round;
    }
}

}  // namespace
