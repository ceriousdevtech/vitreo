// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_independent_queue_work.cpp
/// @brief Work of a queue that does not wait for the others'
///        (GraphicsBackendDevice::QueueWork::Independent).
///
/// Learn, D3D12_COMMAND_QUEUE_PRIORITY and "Multi-engine synchronization": two
/// command queues run beside each other, and only fences order their work. A
/// GPU wait nobody has answered yet stands here for the long work of another
/// queue: it holds the shared stream back for as long as the test likes, so
/// "does not wait for it" needs no timing.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo::graphics;

namespace {

using Work = GraphicsBackendDevice::QueueWork;
using Scope = GraphicsBackendDevice::QueueWorkScope;

constexpr vitreo::u64 kSecond = 1000000000ull;
constexpr unsigned kSize = 16;

[[nodiscard]] std::unique_ptr<BackendComputePipeline> fill_pipeline(GraphicsBackendDevice& device,
                                                                    unsigned level) {
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "kernel void main0(texture2d<float, access::write> u0 [[texture(8)]],\n"
        "                  uint3 id [[thread_position_in_grid]]) {\n"
        "    if (id.x < u0.get_width() && id.y < u0.get_height())\n"
        "        u0.write(float4(" + std::to_string(level) + ".0 / 255.0), id.xy);\n"
        "}\n";
    return device.create_compute_pipeline(pd);
}

class IndependentQueueWork : public ::testing::Test {
protected:
    void SetUp() override {
        if (!device.available()) GTEST_SKIP() << "no Metal device";
        if (!device.supports_fences()) GTEST_SKIP() << "no timeline fences";
        gate = device.create_fence(0);
        done = device.create_fence(0);
        ASSERT_NE(gate, nullptr);
        ASSERT_NE(done, nullptr);
        const Scope work(device, Work::Independent);
        if (MetalSubmitQueue::work() != MetalSubmitQueue::Work::Independent) {
            GTEST_SKIP() << "one stream for every queue";
        }
    }
    void TearDown() override {
        if (gate) (void)gate->signal_cpu(100);
        if (device.available()) EXPECT_TRUE(device.wait_idle());
    }

    [[nodiscard]] std::unique_ptr<BackendTexture2D> texture(const std::uint8_t* pixels = nullptr) {
        BackendTexture2DDesc td{};
        td.width = td.height = kSize;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::RGBA8Unorm;
        td.unordered_access = true;
        td.render_target = true;
        return device.create_texture_2d(td, pixels, pixels != nullptr ? kSize * 4u : 0u);
    }
    [[nodiscard]] bool fill(BackendTexture2D& target, BackendComputePipeline& pipeline) {
        BackendDispatchCall call{};
        call.pipeline = &pipeline;
        call.group_count_x = call.group_count_y = kSize;
        call.group_count_z = 1;
        call.threads_per_group_x = call.threads_per_group_y = call.threads_per_group_z = 1;
        call.textures[8] = &target;
        return device.dispatch(call);
    }
    [[nodiscard]] static int level(BackendTexture2D& source) {
        std::vector<std::uint8_t> pixels(kSize * kSize * 4u, 0);
        if (!source.readback(0, pixels.data(), kSize * 4u)) return -1;
        for (const std::uint8_t value : pixels) {
            if (value != pixels[0]) return -2;
        }
        return pixels[0];
    }
    /// Shared work that ends only once the gate opens.
    void hold_shared_stream() {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(gate->wait_gpu(1));
        device.flush();
    }

    MetalDevice& device = MetalDevice::instance();
    std::unique_ptr<BackendFence> gate;
    std::unique_ptr<BackendFence> done;
};

TEST_F(IndependentQueueWork, RunsWhileSharedWorkStillWaits) {
    auto pipeline = fill_pipeline(device, 40);
    auto target = texture();
    ASSERT_TRUE(pipeline && target);
    ASSERT_TRUE(device.wait_idle());
    hold_shared_stream();
    std::shared_ptr<GpuCompletion> independent;
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(fill(*target, *pipeline));
        ASSERT_TRUE(done->signal(1));
        independent = device.flush_completion();
    }
    ASSERT_NE(independent, nullptr);
    EXPECT_TRUE(done->wait_cpu(1, 10 * kSecond)) << "it waited for the other queue's work";
    EXPECT_TRUE(independent->wait());
    EXPECT_TRUE(independent->ready());
    EXPECT_EQ(gate->completed_value(), 0u);
    ASSERT_TRUE(gate->signal_cpu(1));
    EXPECT_EQ(level(*target), 40);
}

// What waits for everything submitted must not take the independent list,
// submitted last and done first, for all of it: that would free storage the
// GPU still uses.
TEST_F(IndependentQueueWork, DoneEarlyIsNotEverythingDone) {
    ASSERT_TRUE(device.wait_idle());
    std::shared_ptr<GpuCompletion> shared;
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(gate->wait_gpu(1));
        shared = device.flush_completion();
    }
    auto& queue = MetalSubmitQueue::instance();
    const vitreo::u64 held = queue.recording_generation() - 1;
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(done->signal(1));
        ASSERT_TRUE(device.flush_completion()->wait());
    }
    auto everything = device.flush_completion();
    ASSERT_TRUE(shared && everything);
    EXPECT_LT(queue.completed_generation(), held);
    EXPECT_FALSE(shared->ready());
    EXPECT_FALSE(everything->ready());
    ASSERT_TRUE(gate->signal_cpu(1));
    EXPECT_TRUE(shared->wait());
    EXPECT_TRUE(everything->wait());
    EXPECT_GT(queue.completed_generation(), held);
}

// The reverse: shared lists done while an independent one is not.
TEST_F(IndependentQueueWork, SharedWorkRunsWhileItWaits) {
    ASSERT_TRUE(device.wait_idle());
    std::shared_ptr<GpuCompletion> independent;
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(gate->wait_gpu(1));
        independent = device.flush_completion();
    }
    auto& queue = MetalSubmitQueue::instance();
    const vitreo::u64 held = queue.independent_generation();
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(done->signal(1));
        device.flush();
    }
    EXPECT_TRUE(done->wait_cpu(1, 10 * kSecond));
    EXPECT_FALSE(independent->ready());
    EXPECT_LT(queue.completed_generation(), held);
    std::atomic<bool> idle{false};
    std::thread waiter([&] {
        EXPECT_TRUE(device.wait_idle());
        idle.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_FALSE(idle.load()) << "idle with independent work unfinished";
    ASSERT_TRUE(gate->signal_cpu(1));
    waiter.join();
    EXPECT_TRUE(independent->ready());
}

TEST_F(IndependentQueueWork, FencesOrderBothWays) {
    std::array<std::unique_ptr<BackendComputePipeline>, 2> fills{fill_pipeline(device, 60),
                                                                fill_pipeline(device, 90)};
    auto a = texture(), b = texture(), c = texture();
    ASSERT_TRUE(fills[0] && fills[1] && a && b && c);
    hold_shared_stream();
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(fill(*a, *fills[0]));
        ASSERT_TRUE(done->signal(1));
        device.flush();
    }
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(done->wait_gpu(1));
        ASSERT_TRUE(device.copy_texture_2d(b.get(), a.get()));
        ASSERT_TRUE(fill(*a, *fills[1]));
        ASSERT_TRUE(done->signal(2));
        device.flush();
    }
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(done->wait_gpu(2));
        ASSERT_TRUE(device.copy_texture_2d(c.get(), a.get()));
        ASSERT_TRUE(done->signal(3));
        device.flush();
    }
    EXPECT_FALSE(done->wait_cpu(1, 50000000ull));
    ASSERT_TRUE(gate->signal_cpu(1));
    ASSERT_TRUE(done->wait_cpu(3, 10 * kSecond));
    EXPECT_EQ(level(*b), 60);
    EXPECT_EQ(level(*c), 90);
}

// ID3D12Fence::Signal sets the fence at once: a queue that waits goes on, even
// when the signal another queue owes it is still behind long work.
TEST_F(IndependentQueueWork, TheCpuOvertakesAnotherQueuesSignal) {
    auto pipeline = fill_pipeline(device, 40);
    auto target = texture();
    auto passed = device.create_fence(0);
    ASSERT_TRUE(pipeline && target && passed);
    ASSERT_TRUE(device.wait_idle());
    hold_shared_stream();
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(passed->signal(1));
        ASSERT_TRUE(passed->signal(2));
        device.flush();
    }
    for (const unsigned value : {1u, 2u}) {
        {
            const Scope work(device, Work::Independent);
            ASSERT_TRUE(passed->wait_gpu(value));
            ASSERT_TRUE(fill(*target, *pipeline));
            ASSERT_TRUE(done->signal(value));
            device.flush();
        }
        EXPECT_FALSE(done->wait_cpu(value, 50000000ull)) << "it did not wait";
        ASSERT_TRUE(passed->signal_cpu(value));
        EXPECT_TRUE(done->wait_cpu(value, 10 * kSecond)) << "it still waits for the other queue";
    }
    EXPECT_EQ(gate->completed_value(), 0u);
    ASSERT_TRUE(gate->signal_cpu(1));
    EXPECT_EQ(level(*target), 40);
}

// Waits recorded before the other queue's signal, and behind it, in turns.
TEST_F(IndependentQueueWork, AWaitMayComeBeforeItsSignal) {
    auto pipeline = fill_pipeline(device, 40);
    auto target = texture();
    auto turns = device.create_fence(0);
    ASSERT_TRUE(pipeline && target && turns);
    ASSERT_TRUE(device.wait_idle());
    constexpr unsigned kRounds = 20;
    for (vitreo::u64 round = 0; round < kRounds; ++round) {
        const vitreo::u64 value = 2 * round;
        {
            const Scope work(device, Work::Independent);
            ASSERT_TRUE(turns->wait_gpu(value + 1));
            ASSERT_TRUE(fill(*target, *pipeline));
            ASSERT_TRUE(turns->signal(value + 2));
            device.flush();
        }
        {
            const Scope work(device, Work::Shared);
            ASSERT_TRUE(turns->signal(value + 1));
            ASSERT_TRUE(turns->wait_gpu(value + 2));
            ASSERT_TRUE(done->signal(round + 1));
            device.flush();
        }
    }
    EXPECT_TRUE(done->wait_cpu(kRounds, 10 * kSecond));
    EXPECT_EQ(level(*target), 40);
}

// The two halves of a signal: another queue goes on behind the GPU's, and the
// CPU sees the value with its own.
TEST_F(IndependentQueueWork, TheGpusHalfOfASignalLetsAnotherQueueGoOn) {
    auto pipeline = fill_pipeline(device, 60);
    auto written = texture(), copied = texture();
    auto halves = device.create_fence(0);
    ASSERT_TRUE(pipeline && written && copied && halves);
    ASSERT_TRUE(device.wait_idle());
    hold_shared_stream();
    {
        const Scope work(device, Work::Shared);
        ASSERT_TRUE(fill(*written, *pipeline));
        ASSERT_TRUE(halves->signal_gpu(1));
        device.flush();
    }
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(halves->wait_gpu(1));
        ASSERT_TRUE(device.copy_texture_2d(copied.get(), written.get()));
        ASSERT_TRUE(done->signal(1));
        device.flush();
    }
    EXPECT_FALSE(done->wait_cpu(1, 50000000ull)) << "it did not wait";
    ASSERT_TRUE(gate->signal_cpu(1));
    EXPECT_TRUE(done->wait_cpu(1, 10 * kSecond)) << "it waits for the CPU's half";
    EXPECT_EQ(halves->completed_value(), 0u);
    EXPECT_FALSE(halves->wait_cpu(1, 1000000ull));
    ASSERT_TRUE(halves->finish_signal(1));
    EXPECT_EQ(halves->completed_value(), 1u);
    EXPECT_EQ(level(*copied), 60);
}

// The guest may use a resource on any queue as soon as its creation returned,
// with no fence: its first contents come first even when they are written
// behind other work of the shared stream.
TEST_F(IndependentQueueWork, NewResourcesHaveTheirContents) {
    std::vector<std::uint8_t> pixels(kSize * kSize * 4u, 77);
    auto uploaded = texture(), zeroed = texture();
    ASSERT_TRUE(uploaded && zeroed);
    hold_shared_stream();
    auto source = texture(pixels.data());
    auto blank = texture();
    ASSERT_TRUE(source && blank);
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(device.copy_texture_2d(uploaded.get(), source.get()));
        ASSERT_TRUE(device.copy_texture_2d(zeroed.get(), blank.get()));
        ASSERT_TRUE(done->signal(1));
        device.flush();
    }
    EXPECT_FALSE(done->wait_cpu(1, 50000000ull)) << "it ran ahead of the upload";
    ASSERT_TRUE(gate->signal_cpu(1));
    ASSERT_TRUE(done->wait_cpu(1, 10 * kSecond));
    EXPECT_EQ(level(*uploaded), 77);
    EXPECT_EQ(level(*zeroed), 0);
}

// join_independent_work: work no fence orders, after the independent work
// before it and ahead of the independent work after it.
TEST_F(IndependentQueueWork, JoinedWorkRunsBetween) {
    std::array<std::unique_ptr<BackendComputePipeline>, 2> fills{fill_pipeline(device, 60),
                                                                fill_pipeline(device, 90)};
    auto a = texture(), b = texture(), c = texture();
    ASSERT_TRUE(fills[0] && fills[1] && a && b && c);
    ASSERT_TRUE(device.wait_idle());
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(gate->wait_gpu(1));
        ASSERT_TRUE(fill(*a, *fills[0]));
    }
    device.join_independent_work();
    {
        const Scope work(device, Work::None);
        ASSERT_TRUE(device.copy_texture_2d(b.get(), a.get()));
        ASSERT_TRUE(fill(*a, *fills[1]));
    }
    {
        const Scope work(device, Work::Independent);
        ASSERT_TRUE(device.copy_texture_2d(c.get(), a.get()));
        ASSERT_TRUE(done->signal(1));
        device.flush();
    }
    EXPECT_FALSE(done->wait_cpu(1, 50000000ull));
    ASSERT_TRUE(gate->signal_cpu(1));
    ASSERT_TRUE(done->wait_cpu(1, 10 * kSecond));
    EXPECT_EQ(level(*b), 60);
    EXPECT_EQ(level(*c), 90);
}

// Two queues hand a texture back and forth while another thread creates and
// drops resources with contents.
TEST_F(IndependentQueueWork, ManyListsOfBothStreamsWithResourcesInFlight) {
    std::vector<std::unique_ptr<BackendComputePipeline>> fills;
    for (unsigned i = 0; i < 4; ++i) {
        fills.push_back(fill_pipeline(device, 50 + i * 40));
        ASSERT_NE(fills.back(), nullptr);
    }
    auto shared = texture(), copied = texture();
    ASSERT_TRUE(shared && copied);
    std::atomic<bool> stop{false};
    std::atomic<unsigned> wrong{0};
    std::thread creator([&] {
        std::vector<std::uint8_t> pixels(kSize * kSize * 4u, 33);
        while (!stop.load()) {
            auto made = texture(pixels.data());
            auto copy = texture();
            if (!made || !copy || !device.copy_texture_2d(copy.get(), made.get()) ||
                level(*copy) != 33) {
                ++wrong;
            }
        }
    });
    vitreo::u64 value = 0;
    for (unsigned i = 0; i < 400; ++i) {
        {
            const Scope work(device, Work::Shared);
            ASSERT_TRUE(done->wait_gpu(value));
            ASSERT_TRUE(fill(*shared, *fills[i % 4]));
            ASSERT_TRUE(done->signal(++value));
            device.flush();
        }
        {
            const Scope work(device, Work::Independent);
            auto scratch = texture();
            ASSERT_NE(scratch, nullptr);
            ASSERT_TRUE(done->wait_gpu(value));
            ASSERT_TRUE(device.copy_texture_2d(scratch.get(), shared.get()));
            ASSERT_TRUE(device.copy_texture_2d(copied.get(), scratch.get()));
            ASSERT_TRUE(done->signal(++value));
            device.flush();
        }
        if (i % 25 == 24) {
            ASSERT_TRUE(done->wait_cpu(value, 20 * kSecond)) << "list " << i;
            EXPECT_EQ(level(*copied), static_cast<int>(50 + (i % 4) * 40)) << "list " << i;
        }
    }
    stop.store(true);
    creator.join();
    EXPECT_EQ(wrong.load(), 0u);
}

}  // namespace
