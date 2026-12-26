// SPDX-License-Identifier: LGPL-2.1-only
//
// A render pass whose draws never touch depth or stencil leaves the
// depth-stencil view off (MetalSubmitQueue::plan_depth_free).
//
// On a tile-based GPU every attachment of a pass is loaded into tile memory
// at its start and stored at its end. A D3D12 game keeps its depth-stencil
// view bound through lighting and post passes whose pipelines have depth,
// stencil and depth bounds off (Satisfactory: ~450 MB of depth-stencil
// traffic per 1080p frame). Those pipelines get a twin with no depth format
// (BackendPipelineDesc::depth_free_twin) and such a pass is encoded without
// the view. What must not change: the depth contents (no draw wrote them),
// the colour the draws produce, and every pass that does use depth or clears
// it keeps the view. The encoder counter makes the first test fail if the
// view is never left off, not only if leaving it off goes wrong.

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/slim_record.hpp"
#include "graphics/metal/metal_backend_pipeline.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kSide = 4;
constexpr u32 kGreen = 0xFF00FF00u;  // BGRA8 little-endian: A R G B

std::string vertex_at(float z) {
    return std::string(R"(
        #include <metal_stdlib>
        using namespace metal;
        struct main0_in { float2 position [[attribute(0)]]; };
        struct main0_out { float4 position [[position]]; };
        vertex main0_out main0(main0_in in [[stage_in]]) {
            main0_out out = {};
            out.position = float4(in.position, )") +
           std::to_string(z) + R"(, 1.0);
            return out;
        }
    )";
}

constexpr const char* kSolidColour = R"(
    #include <metal_stdlib>
    using namespace metal;
    fragment float4 main0(constant float4& colour [[buffer(0)]]) {
        return colour;
    }
)";

// Red = the depth texture's value at this pixel.
constexpr const char* kDepthToRed = R"(
    #include <metal_stdlib>
    using namespace metal;
    fragment float4 main0(float4 position [[position]],
                          depth2d<float> depth [[texture(0)]]) {
        return float4(depth.read(uint2(position.xy)), 0.0, 0.0, 1.0);
    }
)";

class DepthFreePassTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) {
            GTEST_SKIP() << "no Metal device";
        }
        // Both draw encodings: whole draws and delta-recorded runs.
        delta_record::force_all_for_test(GetParam() ? delta_record::Force::On
                                                    : delta_record::Force::Off);
        static const float positions[]{-1, -1, 3, -1, -1, 3};
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(positions);
        vb.vertex_buffer = true;
        vertices = device().create_buffer(vb, positions);
        colour_a = colour_target();
        colour_b = colour_target();
        BackendTexture2DDesc dd{};
        dd.width = dd.height = kSide;
        dd.mip_levels = dd.array_size = 1;
        dd.pixel_format = PixelFormat::D32Float;
        dd.depth_stencil = true;
        dd.shader_resource = true;
        depth = device().create_texture_2d(dd, nullptr, 0);
        ASSERT_TRUE(vertices && colour_a && colour_b && depth && depth->valid());
    }

    void TearDown() override {
        delta_record::force_all_for_test(delta_record::Force::None);
        slim_record::force_all_for_test(slim_record::Force::None);
    }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }

    static std::unique_ptr<BackendTexture2D> colour_target() {
        BackendTexture2DDesc td{};
        td.width = td.height = kSide;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::BGRA8Unorm;
        td.render_target = true;
        td.shader_resource = true;
        return device().create_texture_2d(td, nullptr, 0);
    }

    static std::unique_ptr<BackendPipeline> pipeline(const std::string& vertex,
                                                     const std::string& fragment,
                                                     u32 key, bool depth_view,
                                                     bool depth_free_twin,
                                                     PixelFormat depth_format = PixelFormat::D32Float) {
        BackendPipelineDesc pdesc{};
        pdesc.vertex_shader_msl = vertex;
        pdesc.fragment_shader_msl = fragment;
        pdesc.vertex_entry_point = "main0";
        pdesc.fragment_entry_point = "main0";
        pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
        pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
        pdesc.color_format = PixelFormat::BGRA8Unorm;
        pdesc.depth_attachment = depth_view;
        if (depth_view) pdesc.depth_format = depth_format;
        pdesc.depth_free_twin = depth_free_twin;
        pdesc.cache_key = key;
        auto made = device().create_pipeline(pdesc);
        EXPECT_TRUE(made && made->valid()) << fragment;
        return made;
    }

    /// The twin compiles in the background; a pass planned before it is
    /// ready keeps its depth view.
    static bool wait_for_twin(BackendPipeline* made) {
        void* state = static_cast<MetalBackendPipeline*>(made)->state();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (metal_depth_free_twin(state) == nullptr) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    BackendDrawCall full_target(BackendPipeline* made, const float* colour) {
        BackendDrawCall call{};
        call.pipeline = made;
        if (colour != nullptr) {
            call.fragment_constants = colour;
            call.fragment_constants_size = 4 * sizeof(float);
        }
        call.topology = BackendPrimitiveTopology::TriangleList;
        call.vertex_count = 3;
        call.vertex_buffer = vertices.get();
        call.vertex_buffers[0] = vertices.get();
        call.viewport = {0, 0, static_cast<float>(kSide), static_cast<float>(kSide), 0, 1};
        return call;
    }

    /// One pass on @p colour (+ @p depth_view) holding @p calls in order.
    void pass(BackendTexture2D* colour, BackendTexture2D* depth_view,
              bool clear_depth, const std::vector<BackendDrawCall>& calls) {
        BackendRenderPassDesc desc{};
        desc.color_targets[0] = colour;
        desc.color_formats[0] = PixelFormat::BGRA8Unorm;
        desc.preserve_color_contents = true;
        desc.depth_stencil_target = depth_view;
        desc.clear_depth = clear_depth;
        desc.depth_clear_value = 1.0f;
        auto open = device().create_render_pass_standalone(desc);
        ASSERT_TRUE(open && open->valid());
        for (const BackendDrawCall& call : calls) ASSERT_TRUE(open->draw(call));
        ASSERT_TRUE(open->end());
    }

    /// Clears depth to 1, then writes @p z everywhere (a depth-writing pass).
    void write_depth(float z, u32 key) {
        auto writer = pipeline(vertex_at(z), kSolidColour, key, true, false);
        ASSERT_TRUE(writer);
        const float black[4]{0, 0, 0, 1};
        BackendDrawCall call = full_target(writer.get(), black);
        call.depth_test_enabled = true;
        call.depth_write_enabled = true;
        call.depth_compare = BackendCompare::Always;
        pass(colour_a.get(), depth.get(), /*clear_depth=*/true, {call});
        kept.push_back(std::move(writer));
    }

    /// The depth texture's value at every pixel, read in a pass without it.
    std::vector<float> depth_values(u32 key) {
        auto reader = pipeline(vertex_at(0.5f), kDepthToRed, key, false, false);
        EXPECT_TRUE(reader);
        if (!reader) return {};
        BackendDrawCall call = full_target(reader.get(), nullptr);
        call.textures[0] = depth.get();
        pass(colour_a.get(), nullptr, false, {call});
        std::vector<u32> image(kSide * kSide, 0);
        EXPECT_TRUE(colour_a->readback(0, image.data(), kSide * 4));
        std::vector<float> out;
        for (const u32 pixel : image) out.push_back(static_cast<float>((pixel >> 16) & 0xFFu) / 255.0f);
        kept.push_back(std::move(reader));
        return out;
    }

    std::vector<u32> pixels(BackendTexture2D* colour) {
        std::vector<u32> out(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(colour->readback(0, out.data(), kSide * 4));
        return out;
    }

    static u64 encoders() { return MetalSubmitQueue::instance().depth_free_encoders(); }
    static u64 fallbacks() { return MetalSubmitQueue::instance().depth_free_fallbacks(); }

    std::unique_ptr<BackendBuffer> vertices;
    std::unique_ptr<BackendTexture2D> colour_a;
    std::unique_ptr<BackendTexture2D> colour_b;
    std::unique_ptr<BackendTexture2D> depth;
    std::vector<std::unique_ptr<BackendPipeline>> kept;
};

TEST_P(DepthFreePassTest, PassOfDepthOffDrawsLeavesTheViewOffAndDepthUnchanged) {
    write_depth(0.25f, 0xDF000001u);
    auto green = pipeline(vertex_at(0.75f), kSolidColour, 0xDF000002u, true, true);
    ASSERT_TRUE(green);
    ASSERT_TRUE(wait_for_twin(green.get())) << "the depth-free twin never compiled";
    (void)pixels(colour_a.get());
    const u64 encoders0 = encoders();
    const u64 fallbacks0 = fallbacks();

    // Depth test, depth writes and stencil off (BackendDrawCall defaults):
    // the draw neither reads nor writes the view it is bound with.
    const float colour[4]{0, 1, 0, 1};
    pass(colour_b.get(), depth.get(), false,
         {full_target(green.get(), colour), full_target(green.get(), colour)});

    for (const u32 pixel : pixels(colour_b.get())) EXPECT_EQ(pixel, kGreen);
    EXPECT_GE(encoders() - encoders0, 1u) << "the pass kept its depth view";
    EXPECT_EQ(fallbacks() - fallbacks0, 0u);
    for (const float value : depth_values(0xDF000003u)) EXPECT_NEAR(value, 0.25f, 1.0f / 255.0f);
}

TEST_P(DepthFreePassTest, ADepthTestingDrawKeepsTheViewForItsWholePass) {
    write_depth(0.25f, 0xDF000011u);
    auto green = pipeline(vertex_at(0.75f), kSolidColour, 0xDF000012u, true, true);
    auto tested = pipeline(vertex_at(0.5f), kSolidColour, 0xDF000013u, true, false);
    ASSERT_TRUE(green && tested);
    ASSERT_TRUE(wait_for_twin(green.get()));
    (void)pixels(colour_a.get());
    const u64 encoders0 = encoders();

    // The second draw is at 0.5 behind the stored 0.25 with LESS: it must
    // fail the test everywhere, which it can only do against the real view.
    const float colour[4]{0, 1, 0, 1};
    const float red[4]{1, 0, 0, 1};
    BackendDrawCall behind = full_target(tested.get(), red);
    behind.depth_test_enabled = true;
    behind.depth_compare = BackendCompare::Less;
    pass(colour_b.get(), depth.get(), false, {full_target(green.get(), colour), behind});

    for (const u32 pixel : pixels(colour_b.get())) EXPECT_EQ(pixel, kGreen);
    EXPECT_EQ(encoders() - encoders0, 0u) << "a pass with a depth-testing draw lost its view";
    for (const float value : depth_values(0xDF000014u)) EXPECT_NEAR(value, 0.25f, 1.0f / 255.0f);
}

TEST_P(DepthFreePassTest, APassThatClearsDepthKeepsTheView) {
    write_depth(0.25f, 0xDF000021u);
    auto green = pipeline(vertex_at(0.75f), kSolidColour, 0xDF000022u, true, true);
    ASSERT_TRUE(green);
    ASSERT_TRUE(wait_for_twin(green.get()));
    (void)pixels(colour_a.get());
    const u64 encoders0 = encoders();

    const float colour[4]{0, 1, 0, 1};
    pass(colour_b.get(), depth.get(), /*clear_depth=*/true, {full_target(green.get(), colour)});

    for (const u32 pixel : pixels(colour_b.get())) EXPECT_EQ(pixel, kGreen);
    EXPECT_EQ(encoders() - encoders0, 0u) << "the clear needs the view";
    for (const float value : depth_values(0xDF000023u)) EXPECT_NEAR(value, 1.0f, 1.0f / 255.0f);
}

// ClearDepthStencilView records a depth-only pass that draws nothing. When
// the pass recorded right after it attaches the same view, the clear becomes
// that pass's load action (fold_trailing_clears_locked) instead of a full
// load and store of the depth buffer on its own.
TEST_P(DepthFreePassTest, ADepthClearFoldsIntoTheNextPassOnTheSameView) {
    write_depth(0.25f, 0xDF000031u);
    auto tested = pipeline(vertex_at(0.5f), kSolidColour, 0xDF000032u, true, false);
    ASSERT_TRUE(tested);
    (void)pixels(colour_a.get());
    const u64 folded0 = MetalSubmitQueue::instance().clears_folded();

    ASSERT_TRUE(depth->clear_depth_stencil(0.75f, 0));
    // 0.5 is in front of the cleared 0.75 with LESS: red everywhere, which
    // needs the clear to have reached this pass.
    const float red[4]{1, 0, 0, 1};
    BackendDrawCall in_front = full_target(tested.get(), red);
    in_front.depth_test_enabled = true;
    in_front.depth_compare = BackendCompare::Less;
    pass(colour_b.get(), depth.get(), false, {in_front});

    for (const u32 pixel : pixels(colour_b.get())) EXPECT_EQ(pixel, 0xFFFF0000u);
    EXPECT_EQ(MetalSubmitQueue::instance().clears_folded() - folded0, 1u)
        << "the clear stayed a pass of its own";
    for (const float value : depth_values(0xDF000033u)) EXPECT_NEAR(value, 0.75f, 1.0f / 255.0f);
}

TEST_P(DepthFreePassTest, ADepthClearBeforeAPassOnAnotherViewStaysAPass) {
    write_depth(0.25f, 0xDF000041u);
    (void)pixels(colour_a.get());
    const u64 folded0 = MetalSubmitQueue::instance().clears_folded();

    ASSERT_TRUE(depth->clear_depth_stencil(0.75f, 0));
    // The next pass reads the depth texture and attaches none: it must see
    // the clear, which it can only do if the clear ran as its own pass.
    const std::vector<float> values = depth_values(0xDF000042u);
    EXPECT_EQ(MetalSubmitQueue::instance().clears_folded() - folded0, 0u);
    for (const float value : values) EXPECT_NEAR(value, 0.75f, 1.0f / 255.0f);
}

// Per aspect: a depth+stencil clear and then a stencil-only clear, both
// before one pass on the view. They fold back to front: the stencil-only
// clear gives the stencil value (the later clear), the earlier one the depth.
TEST_P(DepthFreePassTest, DepthAndStencilOnlyClearsFoldPerAspect) {
    BackendTexture2DDesc dd{};
    dd.width = dd.height = kSide;
    dd.mip_levels = dd.array_size = 1;
    dd.pixel_format = PixelFormat::D32Float_S8Uint;
    dd.depth_stencil = true;
    auto ds = device().create_texture_2d(dd, nullptr, 0);
    ASSERT_TRUE(ds && ds->valid());
    auto stencil_red = pipeline(vertex_at(0.5f), kSolidColour, 0xDF000051u, true, false,
                                PixelFormat::D32Float_S8Uint);
    auto depth_green = pipeline(vertex_at(0.1f), kSolidColour, 0xDF000052u, true, false,
                                PixelFormat::D32Float_S8Uint);
    ASSERT_TRUE(stencil_red && depth_green);
    (void)pixels(colour_b.get());
    const u64 folded0 = MetalSubmitQueue::instance().clears_folded();

    ASSERT_TRUE(ds->clear_depth_stencil_aspects(0.25f, 0, true, true, 0, 0, 1));
    ASSERT_TRUE(ds->clear_depth_stencil_aspects(0.0f, 5, false, true, 0, 0, 1));
    // Red where stencil == 5 (depth off); then green where 0.1 > depth,
    // which is nowhere once depth is 0.25 (a texture never cleared holds 0).
    const float red[4]{1, 0, 0, 1};
    const float green[4]{0, 1, 0, 1};
    BackendDrawCall where_five = full_target(stencil_red.get(), red);
    where_five.stencil_test_enabled = true;
    where_five.stencil_reference = 5;
    where_five.front_stencil.compare = BackendCompare::Equal;
    where_five.back_stencil.compare = BackendCompare::Equal;
    BackendDrawCall nearer = full_target(depth_green.get(), green);
    nearer.depth_test_enabled = true;
    nearer.depth_compare = BackendCompare::Greater;
    pass(colour_b.get(), ds.get(), false, {where_five, nearer});

    for (const u32 pixel : pixels(colour_b.get())) EXPECT_EQ(pixel, 0xFFFF0000u);
    EXPECT_EQ(MetalSubmitQueue::instance().clears_folded() - folded0, 2u)
        << "each clear-only pass should become the pass's load action";
    kept.push_back(std::move(stencil_red));
    kept.push_back(std::move(depth_green));
}

INSTANTIATE_TEST_SUITE_P(Encodings, DepthFreePassTest, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info) {
                             return info.param ? std::string("DeltaRecorded")
                                               : std::string("WholeDraws");
                         });

}  // namespace
