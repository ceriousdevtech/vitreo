// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_command_list.cpp
/// @brief Deferred command recording: record without executing, then replay.
///
/// A command list's defining property is negative -- nothing it records may reach
/// the GPU until it is submitted. A test that only checks the work eventually
/// happens would pass against an implementation that never deferred anything at
/// all, so every test here first asserts the work has *not* happened.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_buffer.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "relocated_draw_util.hpp"

#include <array>
#include <cstdint>
#include <future>
#include <memory>
#include <thread>
#include <vector>

using namespace vitreo::graphics;
using vitreo::u64;
using vitreo::usize;

namespace {

/// Compute pipeline that writes 1.0 into every texel of a u# texture.
[[nodiscard]] std::unique_ptr<BackendComputePipeline> fill_pipeline(
    GraphicsBackendDevice& device) {
    BackendComputePipelineDesc pd{};
    pd.compute_entry_point = "main0";
    pd.compute_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        kernel void main0(
            texture2d<float, access::write> u0 [[texture(8)]],
            uint3 id [[thread_position_in_grid]]) {
            if (id.x < u0.get_width() && id.y < u0.get_height()) {
                u0.write(float4(1.0, 1.0, 1.0, 1.0), id.xy);
            }
        }
    )";
    return device.create_compute_pipeline(pd);
}

[[nodiscard]] std::unique_ptr<BackendTexture2D> cleared_target(
    GraphicsBackendDevice& device) {
    BackendTexture2DDesc td{};
    td.width = td.height = 4;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.unordered_access = true;
    td.render_target = true;
    auto texture = device.create_texture_2d(td, nullptr, 0);
    if (texture) (void)texture->clear_render_target({0.0f, 0.0f, 0.0f, 1.0f});
    return texture;
}

[[nodiscard]] BackendDispatchCall fill_call(BackendComputePipeline* pipeline,
                                            BackendTexture2D* target) {
    BackendDispatchCall call{};
    call.pipeline = pipeline;
    call.group_count_x = call.group_count_y = 4;
    call.group_count_z = 1;
    call.threads_per_group_x = 1;
    call.threads_per_group_y = 1;
    call.threads_per_group_z = 1;
    call.textures[8] = target;
    return call;
}

[[nodiscard]] std::uint8_t first_red(BackendTexture2D& texture) {
    std::vector<std::uint8_t> pixels(4u * 4u * 4u, 0);
    if (!texture.readback(0, pixels.data(), 4u * 4u)) return 0xFFu;
    return pixels[0];
}

} // namespace

TEST(CommandList, RecordsWithoutExecutingUntilSubmitted) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_command_lists()) GTEST_SKIP() << "no command lists";

    auto pipeline = fill_pipeline(device);
    auto target = cleared_target(device);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(target, nullptr);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(list->valid());
    EXPECT_EQ(list->operation_count(), 0u);

    {
        BackendCommandListCapture capture(list.get());
        ASSERT_TRUE(capture.active());
        ASSERT_TRUE(device.dispatch(fill_call(pipeline.get(), target.get())));
    }
    EXPECT_GT(list->operation_count(), 0u)
        << "the dispatch was not captured into the list";

    // The property that matters. Readback drains the queue, so if the dispatch
    // had gone to the immediate stream the texture would already be white.
    EXPECT_EQ(first_red(*target), 0u)
        << "recorded work executed before the list was submitted";

    // An open list may not be submitted: D3D11 hands one back only from
    // FinishCommandList and D3D12 requires Close.
    EXPECT_FALSE(device.submit_command_list(list.get()))
        << "an open list must not run";
    ASSERT_TRUE(list->close());
    EXPECT_TRUE(list->is_closed());

    ASSERT_TRUE(device.submit_command_list(list.get()));
    EXPECT_EQ(first_red(*target), 255u) << "the submitted list did not run";
}

// D3D11 permits executing one command list more than once, so the list must keep
// its resources alive across submissions. If submitting released them, the second
// run would read freed textures -- or crash.
TEST(CommandList, SurvivesBeingSubmittedTwice) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_command_lists()) GTEST_SKIP() << "no command lists";

    auto pipeline = fill_pipeline(device);
    auto target = cleared_target(device);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(target, nullptr);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    {
        BackendCommandListCapture capture(list.get());
        ASSERT_TRUE(capture.active());
        ASSERT_TRUE(device.dispatch(fill_call(pipeline.get(), target.get())));
    }
    ASSERT_TRUE(list->close());

    ASSERT_TRUE(device.submit_command_list(list.get()));
    EXPECT_EQ(first_red(*target), 255u);

    // Clear, then replay the same list. A list whose resources were released on
    // the first submission cannot do this.
    ASSERT_TRUE(target->clear_render_target({0.0f, 0.0f, 0.0f, 1.0f}));
    EXPECT_EQ(first_red(*target), 0u);
    ASSERT_TRUE(device.submit_command_list(list.get()));
    EXPECT_EQ(first_red(*target), 255u) << "the second submission did nothing";

    EXPECT_GT(list->operation_count(), 0u)
        << "submitting must not consume the recording";
}

// Reset discards the recording and reopens the list, which is D3D12's Reset.
TEST(CommandList, ResetDiscardsTheRecordingAndReopens) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_command_lists()) GTEST_SKIP() << "no command lists";

    auto pipeline = fill_pipeline(device);
    auto target = cleared_target(device);
    ASSERT_NE(pipeline, nullptr);
    ASSERT_NE(target, nullptr);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    {
        BackendCommandListCapture capture(list.get());
        ASSERT_TRUE(capture.active());
        ASSERT_TRUE(device.dispatch(fill_call(pipeline.get(), target.get())));
    }
    ASSERT_TRUE(list->close());
    ASSERT_GT(list->operation_count(), 0u);

    ASSERT_TRUE(list->reset());
    EXPECT_EQ(list->operation_count(), 0u) << "reset must discard the recording";
    EXPECT_FALSE(list->is_closed()) << "reset must reopen the list";

    // Submitting the emptied list must do nothing observable.
    ASSERT_TRUE(list->close());
    ASSERT_TRUE(device.submit_command_list(list.get()));
    EXPECT_EQ(first_red(*target), 0u)
        << "a reset list still replayed its old operations";
}

// Capture is per thread, which is the threading contract both guest APIs state.
// Two threads must be able to build two lists without either seeing the other's
// operations -- and work recorded on a thread that is not capturing must still go
// straight to the GPU.
TEST(CommandList, CaptureIsPerThread) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_command_lists()) GTEST_SKIP() << "no command lists";

    auto pipeline = fill_pipeline(device);
    ASSERT_NE(pipeline, nullptr);
    auto captured_target = cleared_target(device);
    auto immediate_target = cleared_target(device);
    ASSERT_NE(captured_target, nullptr);
    ASSERT_NE(immediate_target, nullptr);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);

    // This thread captures; the other does not.
    BackendCommandListCapture capture(list.get());
    ASSERT_TRUE(capture.active());
    ASSERT_TRUE(device.dispatch(
        fill_call(pipeline.get(), captured_target.get())));

    bool other_dispatched = false;
    std::thread other([&] {
        other_dispatched =
            device.dispatch(fill_call(pipeline.get(), immediate_target.get()));
    });
    other.join();
    ASSERT_TRUE(other_dispatched);

    // The other thread was not capturing, so its work ran immediately.
    EXPECT_EQ(first_red(*immediate_target), 255u)
        << "a non-capturing thread's work was captured by another thread's list";
    // And this thread's work is still only in the list.
    EXPECT_EQ(first_red(*captured_target), 0u)
        << "captured work escaped to the immediate stream";
    EXPECT_EQ(list->operation_count(), 1u)
        << "the list captured the other thread's dispatch too";
}

// Nesting capture on one thread is refused rather than silently redirecting to
// the inner list, which would strand the outer list's operations.
TEST(CommandList, NestedCaptureOnOneThreadIsRefused) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_command_lists()) GTEST_SKIP() << "no command lists";

    auto outer = device.create_command_list();
    auto inner = device.create_command_list();
    ASSERT_NE(outer, nullptr);
    ASSERT_NE(inner, nullptr);

    ASSERT_TRUE(outer->begin_capture());
    EXPECT_FALSE(inner->begin_capture()) << "nesting must be refused";
    EXPECT_TRUE(outer->end_capture());
    // Once the outer capture ends the inner one is free to start.
    EXPECT_TRUE(inner->begin_capture());
    EXPECT_TRUE(inner->end_capture());
}

// =============================================================================
// Relocated capture (backend_command_stream.hpp): a D3D11 deferred context's
// draws translated at record time. The contract they implement is D3D11's
// (Learn, ExecuteCommandList; Immediate and Deferred Rendering): nothing a
// list records takes effect before it executes, and it sees resources as they
// are when it executes -- so a buffer's storage is resolved at the splice,
// not at capture. Expected pixels are the colour the draw's constant buffer
// holds when the list runs.
// =============================================================================

namespace {

namespace rd = vitreo::graphics::relocated_draw;

constexpr std::array<float, 4> kRed{1.0f, 0.0f, 0.0f, 1.0f};
constexpr std::array<float, 4> kGreen{0.0f, 1.0f, 0.0f, 1.0f};
constexpr std::array<float, 4> kBlue{0.0f, 0.0f, 1.0f, 1.0f};

/// Every texel of @p texture is @p colour.
[[nodiscard]] bool all_texels(vitreo::graphics::BackendTexture2D& texture,
                              const std::array<float, 4>& colour) {
    const auto got = rd::texels(texture);
    if (got.size() != rd::kSide * rd::kSide) return false;
    for (const std::uint32_t texel : got) {
        if (texel != rd::rgba8(colour)) return false;
    }
    return true;
}

/// Capture one draw relocated into @p list; true when it captured exactly
/// one draw and nothing failed.
[[nodiscard]] bool capture_draw(BackendCommandList& list, BackendPipeline& pipeline,
                                BackendTexture2D& into, BackendBuffer& cb,
                                BackendBuffer* ib = nullptr) {
    auto& device = MetalDevice::instance();
    if (!list.begin_relocated_capture()) return false;
    const bool drew = rd::draw(device, pipeline, into, cb, ib);
    const bool clean = list.relocated_capture_failure() == nullptr &&
                       list.relocated_capture_draws() == 1;
    return list.end_capture() && drew && clean;
}

/// Releases a timeline gate and drains on every exit path.
struct Gate {
    BackendFence* fence;
    ~Gate() {
        if (fence != nullptr) (void)fence->signal_cpu(~0ull >> 1);
        MetalSubmitQueue::instance().drain();
    }
};

}  // namespace

// The draw reads the bytes its buffers hold at the splice. Between capture and
// splice the constant buffer is rewritten and the index buffer it draws
// through stays as it was; the spliced draw shows the new colour, and nothing
// at all before the splice.
TEST(CommandList, RelocatedBindingUsesStorageCurrentAtSplice) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto indexed_target = rd::target(device);
    auto cb = rd::constant_buffer(device, kRed);
    auto ib = rd::index_buffer(device);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && indexed_target &&
                cb && ib);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    ASSERT_TRUE(capture_draw(*list, *pipeline, *indexed_target, *cb, ib.get()));
    // BeginPass, Draw, EndPass each; cb0 twice and the index buffer once.
    EXPECT_EQ(list->operation_count(), 6u);
    EXPECT_EQ(list->relocation_count(), 3u);
    ASSERT_TRUE(list->close());
    EXPECT_TRUE(all_texels(*target, {0, 0, 0, 0}))
        << "a captured draw ran before the splice";

    ASSERT_TRUE(cb->update(0, kGreen.data(), sizeof(kGreen)));
    // A relocated list is spliced, never submitted as captured.
    EXPECT_FALSE(device.submit_command_list(list.get()));
    ASSERT_TRUE(device.can_splice_command_list());
    ASSERT_TRUE(device.splice_command_list(list.get(), 0, 6));
    EXPECT_TRUE(all_texels(*target, kGreen))
        << "the spliced draw read the constant buffer's capture-time bytes";
    EXPECT_TRUE(all_texels(*indexed_target, kGreen));
    // Each range moves once.
    EXPECT_FALSE(device.submit_command_list(list.get()));
    EXPECT_FALSE(device.splice_command_list(list.get(), 0, 7))
        << "a range past the list's end was spliced";
}

TEST(CommandList, RepeatedCaptureRelocatesEachCopyAtItsExecution) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kRed);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && cb);
    auto list = device.create_command_list();
    ASSERT_TRUE(list && capture_draw(*list, *pipeline, *target, *cb));
    const auto end = list->operation_count();
    ASSERT_EQ(end, 3u);
    EXPECT_FALSE(list->repeat_relocated_draw(0, end + 1));
    for (int i = 0; i < 31; ++i) {
        ASSERT_TRUE(list->repeat_relocated_draw(0, end));
    }
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    EXPECT_FALSE(list->repeat_relocated_draw(0, end));
    for (int i = 0; i < 31; ++i) {
        ASSERT_TRUE(list->repeat_relocated_draw(end, 2 * end));
    }
    EXPECT_EQ(list->operation_count(), 2 * end);
    EXPECT_EQ(list->relocation_count(), 2u);
    ASSERT_TRUE(list->close());
    EXPECT_FALSE(list->repeat_relocated_draw(end, 2 * end));
    std::vector<vitreo::u64> hashes;
    struct ResetSink {
        ~ResetSink() {
            MetalSubmitQueue::instance().drain();
            MetalSubmitQueue::set_encode_hash_sink_for_test(nullptr);
        }
    } reset_sink;
    MetalSubmitQueue::set_encode_hash_sink_for_test(&hashes);
    ASSERT_TRUE(cb->update(0, kGreen.data(), sizeof(kGreen), BufferWrite::Discard));
    ASSERT_TRUE(device.splice_command_list(list.get(), 0, end));
    EXPECT_TRUE(all_texels(*target, kGreen));
    ASSERT_TRUE(cb->update(0, kBlue.data(), sizeof(kBlue), BufferWrite::Discard));
    ASSERT_TRUE(device.splice_command_list(list.get(), end, list->operation_count()));
    list.reset();
    cb.reset();
    pipeline.reset();
    EXPECT_TRUE(all_texels(*target, kBlue));
    MetalSubmitQueue::instance().drain();
    EXPECT_EQ(hashes.size(), 64u) << "every repeated draw must reach the encoder";
}

// A spliced list's passes follow the stream's pass rules, as passes recorded
// on the immediate context do: consecutive draws into one target, each in a
// pass of its own as a D3D11 draw makes, fold into one encoder instead of an
// encoder per draw. Both draws still land, in order.
TEST(CommandList, SplicedPassesIntoOneTargetFoldLikeImmediateOnes) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto red = rd::constant_buffer(device, kRed);
    auto green = rd::constant_buffer(device, kGreen);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && red && green);

    // The immediate reference: two draws, one fold.
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    const u64 immediate_before = queue.passes_folded();
    ASSERT_TRUE(rd::draw(device, *pipeline, *target, *red));
    ASSERT_TRUE(rd::draw(device, *pipeline, *target, *green));
    const u64 immediate_folds = queue.passes_folded() - immediate_before;
    queue.drain();
    if (immediate_folds == 0) GTEST_SKIP() << "pass-fold is off";
    EXPECT_TRUE(all_texels(*target, kGreen));

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *green));
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *red));
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *green));
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *red));
    ASSERT_EQ(list->operation_count(), 12u);
    ASSERT_TRUE(list->close());
    const u64 before = queue.passes_folded();
    ASSERT_TRUE(device.splice_command_list(list.get(), 0, 12));
    // The last draw wins: the folded draws ran in list order.
    EXPECT_TRUE(all_texels(*target, kRed));
    // Counted once the list has run: an encode lane folds a spliced list
    // when it encodes it, after the splice returns.
    EXPECT_EQ(queue.passes_folded() - before, 3u)
        << "each spliced draw kept a pass (an encoder) of its own";
}

// Spliced lists are encoded on encode lanes in parallel, each in a command
// buffer enqueued in stream order (VITREO_METAL_ENCODE_LANES=0: spliced into
// the stream). Whichever lane finishes first, the GPU runs the lists and the
// stream's own draws in the order they were spliced and recorded: sixteen
// one-draw lists into one target leave the last list's colour, and a stream
// draw recorded after them overwrites it.
TEST(CommandList, SplicedListsRunInStreamOrder) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto red = rd::constant_buffer(device, kRed);
    auto green = rd::constant_buffer(device, kGreen);
    auto blue = rd::constant_buffer(device, kBlue);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && red && green &&
                blue);
    for (int round = 0; round < 4; ++round) {
        // A stream draw first, so each round's lists follow stream work.
        ASSERT_TRUE(rd::draw(device, *pipeline, *target, *blue));
        std::vector<std::unique_ptr<BackendCommandList>> lists;
        for (int i = 0; i < 16; ++i) {
            auto list = device.create_command_list();
            ASSERT_NE(list, nullptr);
            ASSERT_TRUE(capture_draw(*list, *pipeline, *target,
                                     (i % 2) == 0 ? *red : *green));
            ASSERT_TRUE(list->close());
            lists.push_back(std::move(list));
        }
        for (auto& list : lists) {
            ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                                   list->operation_count()));
        }
        EXPECT_TRUE(all_texels(*target, kGreen))
            << "round " << round << ": the last spliced list did not win";
        ASSERT_TRUE(rd::draw(device, *pipeline, *target, *blue));
        EXPECT_TRUE(all_texels(*target, kBlue))
            << "round " << round << ": a stream draw after the lists lost";
    }
}

// A captured draw's inline constants live in its list's capture arena, not
// in vectors of their own. Spliced, the draw is encoded later (on an encode
// lane, or with the stream's list), so the arena must outlive a list the
// guest releases the moment ExecuteCommandList returns.
TEST(CommandList, InlineConstantsOutliveAListDestroyedAfterSplice) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kGreen);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && cb);
    std::array<float, 64> constants{};
    for (usize i = 0; i < constants.size(); ++i) constants[i] = 0.25f * i;
    for (int i = 0; i < 8; ++i) {
        auto list = device.create_command_list();
        ASSERT_NE(list, nullptr);
        ASSERT_TRUE(list->begin_relocated_capture());
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target.get();
        pass_desc.color_formats[0] = PixelFormat::RGBA8Unorm;
        pass_desc.preserve_color_contents = true;
        auto pass = device.create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(pass && pass->valid());
        BackendDrawCall call{};
        call.pipeline = pipeline.get();
        call.topology = BackendPrimitiveTopology::TriangleList;
        call.instance_count = 1;
        call.vertex_count = 3;
        call.viewport = {0.0f, 0.0f, static_cast<float>(rd::kSide),
                         static_cast<float>(rd::kSide), 0.0f, 1.0f};
        call.fragment_constant_buffers[0] = cb.get();
        call.vertex_constants = constants.data();
        call.vertex_constants_size = sizeof(constants);
        call.fragment_constants = constants.data();
        call.fragment_constants_size = sizeof(constants);
        ASSERT_TRUE(pass->draw(call));
        ASSERT_TRUE(pass->end());
        ASSERT_EQ(list->relocated_capture_failure(), nullptr);
        ASSERT_TRUE(list->end_capture());
        ASSERT_TRUE(list->close());
        // The caller's bytes change after capture: the list keeps its copy.
        constants[0] = -1.0f;
        ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                               list->operation_count()));
        list.reset();  // released before the encoder has seen its ops
    }
    EXPECT_TRUE(all_texels(*target, kGreen));
}

// Captured native state and late-bound buffers survive their frontend owners,
// including a list spliced in two ranges then destroyed before readback.
TEST(CommandList, SplicedDrawResourcesOutliveReleasedBindings) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kGreen);
    auto ib = rd::index_buffer(device);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && cb && ib);
    auto list = device.create_command_list();
    ASSERT_TRUE(list && list->begin_relocated_capture());
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(rd::draw(device, *pipeline, *target, *cb, ib.get()));
    }
    const auto split = list->operation_count();
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(rd::draw(device, *pipeline, *target, *cb, ib.get()));
    }
    ASSERT_EQ(list->relocated_capture_failure(), nullptr);
    ASSERT_TRUE(list->end_capture());
    ASSERT_TRUE(list->close());
    pipeline.reset();  // native state was captured, unlike buffer storage
    ASSERT_TRUE(device.splice_command_list(list.get(), 0, split));
    ASSERT_TRUE(device.splice_command_list(list.get(), split,
                                           list->operation_count()));
    cb.reset();
    ib.reset();
    list.reset();
    EXPECT_TRUE(all_texels(*target, kGreen));
}

// Binding reuse is local to a splice. A DISCARD between ranges of the same
// list must affect the later range without changing the already queued draw.
TEST(CommandList, SpliceRangesResolveSharedBuffersAgainAfterDiscard) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto first = rd::target(device);
    auto second = rd::target(device);
    auto cb = rd::constant_buffer(device, kGreen);
    ASSERT_TRUE(pipeline && pipeline->valid() && first && second && cb);
    auto list = device.create_command_list();
    ASSERT_TRUE(list && list->begin_relocated_capture());
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(rd::draw(device, *pipeline, *first, *cb));
    }
    const auto split = list->operation_count();
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(rd::draw(device, *pipeline, *second, *cb));
    }
    ASSERT_TRUE(list->end_capture());
    ASSERT_TRUE(list->close());
    ASSERT_TRUE(device.splice_command_list(list.get(), 0, split));
    ASSERT_TRUE(cb->update(0, kBlue.data(), sizeof(kBlue), BufferWrite::Discard));
    ASSERT_TRUE(device.splice_command_list(list.get(), split,
                                           list->operation_count()));
    list.reset();
    cb.reset();
    pipeline.reset();
    EXPECT_TRUE(all_texels(*first, kGreen));
    EXPECT_TRUE(all_texels(*second, kBlue));
}

// Hold the encoder before several adjacent blocks reach it. Their arenas and
// bindings are released by the caller while all their GPU work is pending;
// completion must cover all the ordered work, including its final colour.
TEST(CommandList, PendingBlocksKeepEveryArenaUntilTheirFinalGeneration) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto red = rd::constant_buffer(device, kRed);
    auto green = rd::constant_buffer(device, kGreen);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && red && green);
    std::vector<std::unique_ptr<BackendCommandList>> lists;
    for (int i = 0; i < 16; ++i) {
        auto list = device.create_command_list();
        ASSERT_TRUE(list && list->begin_relocated_capture());
        for (int j = 0; j < 32; ++j) {
            ASSERT_TRUE(rd::draw(device, *pipeline, *target,
                                 i % 2 ? *green : *red));
        }
        ASSERT_TRUE(list->end_capture());
        ASSERT_TRUE(list->close());
        lists.push_back(std::move(list));
    }
    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    struct Unblock {
        std::shared_ptr<std::promise<void>> signal;
        void open() { if (signal) { signal->set_value(); signal.reset(); } }
        ~Unblock() { open(); }
    } unblock{release};
    auto& queue = MetalSubmitQueue::instance();
    queue.record_encode([entered, released](void*) {
        entered->set_value();
        released.wait();
    });
    (void)queue.submit();
    ASSERT_EQ(entered_future.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    for (auto& list : lists) {
        ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                               list->operation_count()));
    }
    const u64 final_generation = queue.recording_generation() - 1;
    EXPECT_LT(queue.completed_generation(), final_generation);
    lists.clear();
    pipeline.reset();
    red.reset();
    green.reset();
    unblock.open();
    ASSERT_TRUE(queue.wait_for_generation(final_generation));
    EXPECT_TRUE(all_texels(*target, kGreen));
}

// A spliced list's buffers are stamped with the generation the list runs in,
// even with stream work recorded and not yet submitted before it: with
// encode lanes the list is a generation of its own after that work, and a
// stamp naming the earlier one would let the storage be reclaimed while the
// list has still to run.
TEST(CommandList, SplicedListStampsTheGenerationItRunsIn) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto other = rd::target(device);
    auto cb = rd::constant_buffer(device, kRed);
    auto stream_cb = rd::constant_buffer(device, kGreen);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && other && cb &&
                stream_cb);
    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    ASSERT_TRUE(list->close());
    // Unsubmitted stream work ahead of the splice.
    ASSERT_TRUE(rd::draw(device, *pipeline, *other, *stream_cb));
    const u64 stream_gen = MetalSubmitQueue::last_recorded_generation();
    ASSERT_NE(stream_gen, 0u);
    ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                           list->operation_count()));
    const u64 list_gen = MetalSubmitQueue::last_recorded_generation();
    EXPECT_GE(list_gen, stream_gen);
    EXPECT_EQ(MetalDevice::buffer_storage_gen_for_test(*cb), list_gen)
        << "the stamp names a generation other than the one the list runs in";
    EXPECT_TRUE(all_texels(*target, kRed));
    EXPECT_TRUE(all_texels(*other, kGreen));
}

// The bind stamp a draw takes -- the generation that may read the storage --
// is the splice's recording, never one taken at capture: a stamp from capture
// would let the storage be reused while the list, run later, still reads it.
TEST(CommandList, CapturedDrawStampsSpliceGeneration) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kBlue);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && cb);
    const u64 before = MetalDevice::buffer_storage_gen_for_test(*cb);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    EXPECT_EQ(MetalDevice::buffer_storage_gen_for_test(*cb), before)
        << "the capture stamped the buffer";
    ASSERT_TRUE(list->close());
    // Two lists later: the stamp must name the recording the splice joins.
    for (int i = 0; i < 2; ++i) {
        queue.record_debug_marker(MetalSubmitQueue::DebugMarker::Signpost,
                                  "advance");
        (void)queue.submit();
    }
    const u64 splice_gen = queue.recording_generation();
    ASSERT_GT(splice_gen, before);
    ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                           list->operation_count()));
    EXPECT_EQ(MetalDevice::buffer_storage_gen_for_test(*cb), splice_gen);
    EXPECT_TRUE(all_texels(*target, kBlue));
}

// Capture takes no pin on a buffer's DISCARD-pool slice. The slice's last
// reader retires; with the draw only captured, the slab is reclaimable, and
// the splice -- run after the reclaim -- still draws the buffer's bytes.
TEST(CommandList, CaptureDoesNotPinSlices) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture() || !device.supports_fences()) {
        GTEST_SKIP() << "no relocation or no fences";
    }
    auto& queue = MetalSubmitQueue::instance();
    queue.drain();
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kRed);
    ASSERT_TRUE(pipeline && pipeline->valid() && target && cb);
    auto gate = device.create_fence(0);
    ASSERT_NE(gate, nullptr);
    Gate guard{gate.get()};

    // The owned storage is read by a list the GPU is held behind, so a
    // DISCARD renames into a pool slice.
    ASSERT_TRUE(gate->wait_gpu(1));
    void* const owned = MetalDevice::buffer_storage_for_test(*cb);
    MetalDevice::note_buffer_bind_for_test(*cb);
    ASSERT_TRUE(cb->update(0, kGreen.data(), sizeof(kGreen),
                           BufferWrite::Discard));
    void* const slice = MetalDevice::buffer_storage_for_test(*cb);
    ASSERT_NE(slice, owned) << "the DISCARD did not rename";
    const u64 held = queue.submit();
    ASSERT_NE(held, 0u);

    // Captured while the owned storage is still read: a handle() here would
    // pin the slice for this recording.
    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    ASSERT_TRUE(list->close());

    ASSERT_TRUE(gate->signal_cpu(1));
    ASSERT_TRUE(queue.wait_for_generation(held));
    // The slice was handed out for the held recording and the one after it
    // (the tag margin): retire that one too, with work of its own.
    queue.record_debug_marker(MetalSubmitQueue::DebugMarker::Signpost, "retire");
    queue.drain();
    EXPECT_TRUE(metal_discard_pool_reclaim_for_test(slice))
        << "a captured draw pinned the buffer's slice";

    ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                           list->operation_count()));
    EXPECT_TRUE(all_texels(*target, kGreen))
        << "the splice after the reclaim lost the buffer's bytes";
}

// Only a render pass and its draws relocate. A dispatch in a relocated
// capture fails it; rollback discards what was captured, and the list is
// usable again.
TEST(CommandList, RelocatedCaptureRefusesOtherOpsAndRollsBack) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    if (!device.supports_relocated_capture()) GTEST_SKIP() << "no relocation";
    auto fill = fill_pipeline(device);
    auto uav_target = cleared_target(device);
    auto pipeline = rd::colour_pipeline(device);
    auto target = rd::target(device);
    auto cb = rd::constant_buffer(device, kBlue);
    ASSERT_TRUE(fill && uav_target && pipeline && target && cb);

    auto list = device.create_command_list();
    ASSERT_NE(list, nullptr);
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    const usize mark = list->operation_count();
    ASSERT_TRUE(list->begin_relocated_capture());
    EXPECT_EQ(list->relocated_capture_failure(), nullptr);
    ASSERT_TRUE(device.dispatch(fill_call(fill.get(), uav_target.get())));
    EXPECT_NE(list->relocated_capture_failure(), nullptr)
        << "a dispatch was relocated";
    ASSERT_TRUE(list->end_capture());
    ASSERT_TRUE(list->rollback(mark));
    EXPECT_EQ(list->operation_count(), mark);
    EXPECT_EQ(list->relocation_count(), 1u);
    // A new capture starts clean.
    ASSERT_TRUE(capture_draw(*list, *pipeline, *target, *cb));
    EXPECT_EQ(list->relocation_count(), 2u);
    ASSERT_TRUE(list->close());
    ASSERT_TRUE(device.splice_command_list(list.get(), 0,
                                           list->operation_count()));
    EXPECT_TRUE(all_texels(*target, kBlue));
    EXPECT_EQ(first_red(*uav_target), 0u)
        << "the rolled-back dispatch ran";
}
