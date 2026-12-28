// SPDX-License-Identifier: LGPL-2.1-only
//
// Pipelines that compile in the background (BackendPipelineDesc::
// deferred_compile). A D3D11 or D3D9 pipeline exists from its first draw on,
// and a new scene brings dozens in one frame: built one after the other at
// their draws they stopped the frame for seconds. Create returns at once,
// the draws are recorded, and the first one encoded waits. What must not
// change: every draw is drawn, in order, with its own shaders, and a pipeline
// Metal refuses loses its own draws only.

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"
#include "graphics/shaders/compile_profile.hpp"

#include <memory>
#include <string>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kSide = 16;

constexpr const char* kVertex = R"(
    #include <metal_stdlib>
    using namespace metal;
    struct main0_in { float2 position [[attribute(0)]]; };
    struct main0_out { float4 position [[position]]; };
    vertex main0_out main0(main0_in in [[stage_in]]) {
        main0_out out = {};
        out.position = float4(in.position, 0.5, 1.0);
        return out;
    }
)";

/// A source no cache has seen (the salt), whose blue channel is @p blue.
/// Its loops give the compiler some work, so builds overlap.
std::string fragment_with_blue(u32 blue) {
    static const u64 salt = compile_profile::now_ns();
    std::string text = "#include <metal_stdlib>\nusing namespace metal;\n// " +
                       std::to_string(salt) + "\n";
    text += "fragment float4 main0(float4 position [[position]]) {\n    float sum = 0.0;\n";
    for (u32 i = 0; i < 40; ++i) {
        text += "    for (int i = 0; i < 2; ++i) sum += sin(position.x * " + std::to_string(i + blue + 1) +
                ".5 + sum);\n";
    }
    text += "    return float4(sum > 1.0e9 ? 1.0 : 0.0, 0.0, " + std::to_string(blue) +
            ".0 / 255.0, 1.0);\n}\n";
    return text;
}

class DeferredPipelineTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        delta_record::force_all_for_test(GetParam() ? delta_record::Force::On
                                                    : delta_record::Force::Off);
        static const float positions[]{-1, -1, 3, -1, -1, 3};
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(positions);
        vb.vertex_buffer = true;
        vertices = device().create_buffer(vb, positions);
        BackendTexture2DDesc td{};
        td.width = td.height = kSide;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::BGRA8Unorm;
        td.render_target = true;
        td.shader_resource = true;
        const std::vector<u32> black(kSide * kSide, 0u);
        target = device().create_texture_2d(td, black.data(), kSide * 4);
        ASSERT_TRUE(vertices && target);
    }
    void TearDown() override { delta_record::force_all_for_test(delta_record::Force::None); }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }

    static BackendPipelineDesc description(const std::string& fragment, u32 key) {
        BackendPipelineDesc desc{};
        desc.vertex_shader_msl = kVertex;
        desc.fragment_shader_msl = fragment;
        desc.vertex_entry_point = "main0";
        desc.fragment_entry_point = "main0";
        desc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
        desc.vertex_stride = desc.vertex_buffer_strides[0] = 8;
        desc.color_format = PixelFormat::BGRA8Unorm;
        desc.cache_key = key;
        desc.deferred_compile = true;
        return desc;
    }

    /// Draw i of a pass covers only column i.
    BackendDrawCall column(BackendPipeline* made, u32 i) {
        BackendDrawCall call{};
        call.pipeline = made;
        call.topology = BackendPrimitiveTopology::TriangleList;
        call.vertex_count = 3;
        call.vertex_buffer = vertices.get();
        call.vertex_buffers[0] = vertices.get();
        call.viewport = {static_cast<float>(i), 0, 1, static_cast<float>(kSide), 0, 1};
        return call;
    }

    void pass(const std::vector<BackendDrawCall>& calls) {
        BackendRenderPassDesc desc{};
        desc.color_targets[0] = target.get();
        desc.color_formats[0] = PixelFormat::BGRA8Unorm;
        desc.preserve_color_contents = true;
        auto open = device().create_render_pass_standalone(desc);
        ASSERT_TRUE(open && open->valid());
        for (const BackendDrawCall& call : calls) ASSERT_TRUE(open->draw(call));
        ASSERT_TRUE(open->end());
    }

    /// The blue byte of each column's top pixel.
    std::vector<u32> row() {
        std::vector<u32> image(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(target->readback(0, image.data(), kSide * 4));
        std::vector<u32> out;
        for (u32 i = 0; i < kSide; ++i) out.push_back(image[i] & 0xFFu);
        return out;
    }

    std::unique_ptr<BackendBuffer> vertices;
    std::unique_ptr<BackendTexture2D> target;
};

TEST_P(DeferredPipelineTest, AFrameOfNewPipelinesIsBuiltSideBySideAndDrawnInOrder) {
    const u32 base = GetParam() ? 100u : 20u;
    auto& totals = compile_profile::totals();
    totals.max_in_flight[compile_profile::MetalRenderState].store(0);
    std::vector<std::unique_ptr<BackendPipeline>> made;
    std::vector<BackendDrawCall> calls;
    const u64 t0 = compile_profile::now_ns();
    for (u32 i = 0; i < kSide; ++i) {
        made.push_back(device().create_pipeline(description(fragment_with_blue(base + i), base + i)));
        ASSERT_TRUE(made.back() && made.back()->valid());
        calls.push_back(column(made.back().get(), i));
    }
    const u64 created = compile_profile::now_ns();
    pass(calls);
    const std::vector<u32> blues = row();
    const u64 drawn = compile_profile::now_ns();
    for (u32 i = 0; i < kSide; ++i) EXPECT_EQ(blues[i], base + i) << "column " << i;
    // Creating them waits for none; building is where the time goes.
    EXPECT_LT((created - t0) * 2, drawn - t0);
    EXPECT_GE(totals.max_in_flight[compile_profile::MetalRenderState].load(), 2u);
}

TEST_P(DeferredPipelineTest, ARefusedPipelineLosesItsOwnDrawsOnly) {
    const u32 base = GetParam() ? 200u : 180u;
    auto good = device().create_pipeline(description(fragment_with_blue(base), base));
    auto bad = device().create_pipeline(description("this is not a shader", base + 1));
    auto last = device().create_pipeline(description(fragment_with_blue(base + 2), base + 2));
    ASSERT_TRUE(good && bad && last);
    const u64 dropped = MetalSubmitQueue::instance().draws_dropped();
    pass({column(good.get(), 0), column(bad.get(), 1), column(bad.get(), 2), column(last.get(), 3)});
    const std::vector<u32> blues = row();
    EXPECT_EQ(blues[0], base);
    EXPECT_EQ(blues[1], 0u);
    EXPECT_EQ(blues[2], 0u);
    EXPECT_EQ(blues[3], base + 2);
    EXPECT_EQ(MetalSubmitQueue::instance().draws_dropped() - dropped, 2u);
}

TEST_P(DeferredPipelineTest, ARecordedDrawOutlivesItsPipeline) {
    const u32 base = GetParam() ? 240u : 230u;
    auto made = device().create_pipeline(description(fragment_with_blue(base), base));
    ASSERT_TRUE(made);
    pass({column(made.get(), 0)});
    made.reset();
    EXPECT_EQ(row()[0], base);
}

/// A compute pipeline of @p body, built in the background.
std::unique_ptr<BackendComputePipeline> kernel(u32 value, const std::string& body) {
    static const u64 salt = compile_profile::now_ns();
    BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = "#include <metal_stdlib>\nusing namespace metal;\n// " +
                              std::to_string(salt) + " " + std::to_string(value) + "\n" + body;
    desc.compute_entry_point = "main0";
    desc.cache_key = salt + value;
    desc.deferred_compile = true;
    return MetalDevice::instance().create_compute_pipeline(desc);
}

// Each kernel doubles the word and adds its bit: a dispatch lost or out of
// order shows in the binary value.
TEST(DeferredComputePipelineTest, DispatchesRunInOrderAndARefusedOneIsLeftOut) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const auto body = [](u32 value) {
        return "kernel void main0(device uint* words [[buffer(2)]]) {\n    words[0] = words[0] * 2 + " +
               std::to_string(value) + ";\n}\n";
    };
    const std::vector<u32> zero(4, 0u);
    BackendBufferDesc desc{};
    desc.byte_width = 16;
    desc.unordered_access = true;
    auto words = device.create_buffer(desc, zero.data());
    ASSERT_TRUE(words);
    std::vector<std::unique_ptr<BackendComputePipeline>> made;
    made.push_back(kernel(1, body(1)));
    made.push_back(kernel(2, body(0)));
    made.push_back(kernel(3, "this is not a kernel"));
    made.push_back(kernel(4, body(1)));
    for (const auto& pipeline : made) {
        ASSERT_TRUE(pipeline && pipeline->valid());
        BackendDispatchCall call{};
        call.pipeline = pipeline.get();
        call.group_count_x = call.group_count_y = call.group_count_z = 1;
        call.buffers[2] = words.get();
        ASSERT_TRUE(device.dispatch(call));
    }
    BackendHeapDesc hd{};
    hd.size = 16;
    hd.cpu_visible = hd.buffers_only = true;
    auto download = device.create_heap(hd);
    ASSERT_TRUE(download && download->host_pointer());
    ASSERT_TRUE(device.copy_buffer_region(download->buffer(), 0, words.get(), 0, 16));
    ASSERT_TRUE(device.wait_idle());
    EXPECT_EQ(*static_cast<const u32*>(download->host_pointer()), 0b101u);
}

INSTANTIATE_TEST_SUITE_P(WholeAndDeltaRecords, DeferredPipelineTest, ::testing::Bool());

}  // namespace
