// SPDX-License-Identifier: LGPL-2.1-only
//
// BackendTexture2D::discard_subresource (D3D12 DiscardResource: "the
// contents become undefined") on the Metal queue: a discard marker, never
// encoded, that turns the load of the next pass attaching that view into
// DontCare and drops the store of the pass before it. Keeping the contents
// is also a defined outcome, so whatever the marker cannot prove safe it
// leaves alone. What must hold:
//
//  - texels drawn after the discard read back exactly (full and partial
//    redraws), so a pass that lost its store is never continued;
//  - a write between the discard and the pass (an upload) cancels it: the
//    pass loads what was uploaded;
//  - a discard while the texture's pass has not ended is ignored: that
//    pass's later draws are kept;
//  - a depth-only discard of a depth-stencil texture keeps the stencil.
//
// The counters make each test fail if the marker never takes effect.

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kSide = 64;

constexpr const char* kFullScreen = R"(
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

constexpr const char* kPattern = R"(
    #include <metal_stdlib>
    using namespace metal;
    fragment float4 main0(float4 position [[position]],
                          constant float4& salt [[buffer(0)]]) {
        const uint x = uint(position.x), y = uint(position.y);
        const uint s = uint(salt.x);
        return float4(float((x * 7u + y * 3u + s) & 255u),
                      float((x ^ y ^ s) & 255u),
                      float((x * y + s) & 255u), 255.0) / 255.0;
    }
)";

u32 texel(u32 x, u32 y, u32 s) {
    const u32 r = (x * 7u + y * 3u + s) & 255u;
    const u32 g = (x ^ y ^ s) & 255u;
    const u32 b = (x * y + s) & 255u;
    return r | (g << 8) | (b << 16) | (255u << 24);  // RGBA8 in memory
}

class DiscardMarkerTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
        static const float positions[]{-1, -1, 3, -1, -1, 3};
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(positions);
        vb.vertex_buffer = true;
        vertices = device().create_buffer(vb, positions);
        BackendTexture2DDesc td{};
        td.width = td.height = kSide;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = PixelFormat::RGBA8Unorm;
        td.render_target = true;
        td.shader_resource = true;
        target = device().create_texture_2d(td, nullptr, 0);
        colour = pipeline(false, 0xD15CA0D0u);
        ASSERT_TRUE(vertices && target && target->valid() && colour);
        MetalSubmitQueue::set_pass_merge_for_test(true);
    }

    void TearDown() override { MetalSubmitQueue::set_pass_merge_for_test(std::nullopt); }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }
    static MetalSubmitQueue& queue() { return MetalSubmitQueue::instance(); }

    std::unique_ptr<BackendPipeline> pipeline(bool depth_stencil, u32 key) {
        BackendPipelineDesc pdesc{};
        pdesc.vertex_shader_msl = kFullScreen;
        pdesc.fragment_shader_msl = kPattern;
        pdesc.vertex_entry_point = "main0";
        pdesc.fragment_entry_point = "main0";
        pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
        pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
        pdesc.color_format = PixelFormat::RGBA8Unorm;
        pdesc.depth_attachment = depth_stencil;
        if (depth_stencil) pdesc.depth_format = PixelFormat::D32Float_S8Uint;
        pdesc.cache_key = key;
        auto made = device().create_pipeline(pdesc);
        EXPECT_TRUE(made && made->valid());
        return made;
    }

    BackendDrawCall call(float salt, u32 x0, u32 width) {
        constants = {salt, 0, 0, 0};
        BackendDrawCall c{};
        c.pipeline = colour.get();
        c.fragment_constants = constants.data();
        c.fragment_constants_size = sizeof(constants);
        c.topology = BackendPrimitiveTopology::TriangleList;
        c.vertex_count = 3;
        c.vertex_buffer = vertices.get();
        c.vertex_buffers[0] = vertices.get();
        c.viewport = {0, 0, float(kSide), float(kSide), 0, 1};
        c.scissor_enabled = width != kSide;
        c.scissor = {int(x0), 0, int(x0 + width), int(kSide)};  // left, top, right, bottom
        return c;
    }

    /// One pass on the target: each draw in @p draws as (salt, x0, width),
    /// with @p between (when set) run after the first draw.
    void pass(std::vector<std::array<u32, 3>> draws, bool preserve,
              const std::function<void()>& between = nullptr,
              BackendTexture2D* depth = nullptr, BackendPipeline* pipe = nullptr) {
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target.get();
        pass_desc.color_formats[0] = PixelFormat::RGBA8Unorm;
        pass_desc.preserve_color_contents = preserve;
        pass_desc.color_contents_undefined = undefined ? 1u : 0u;
        pass_desc.depth_stencil_target = depth;
        auto open = device().create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(open && open->valid());
        for (usize i = 0; i < draws.size(); ++i) {
            BackendDrawCall c = call(float(draws[i][0]), draws[i][1], draws[i][2]);
            if (pipe != nullptr) {
                c.pipeline = pipe;
                // Depth is read, so the pass attaches it (not depth-free).
                c.depth_test_enabled = true;
                c.depth_compare = BackendCompare::Always;
            }
            ASSERT_TRUE(open->draw(c));
            if (i == 0 && between) between();
        }
        ASSERT_TRUE(open->end());
    }

    std::vector<u32> pixels() {
        std::vector<u32> out(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(target->readback(0, out.data(), kSide * 4));
        return out;
    }

    template <typename F>
    static u32 mismatches(const std::vector<u32>& image, F expect) {
        u32 bad = 0;
        for (u32 y = 0; y < kSide; ++y)
            for (u32 x = 0; x < kSide; ++x)
                if (image[y * kSide + x] != expect(x, y)) ++bad;
        return bad;
    }

    std::unique_ptr<BackendBuffer> vertices;
    std::unique_ptr<BackendTexture2D> target;
    std::unique_ptr<BackendPipeline> colour;
    std::array<float, 4> constants{};
    /// The passes begin with the target's contents undefined
    /// (BackendRenderPassDesc::color_contents_undefined).
    bool undefined{false};
};

/// Left half as salt @p a drew it, right half as salt @p b did.
u32 halves(u32 x, u32 y, u32 a, u32 b) { return texel(x, y, x < kSide / 2 ? a : b); }

TEST_F(DiscardMarkerTest, FullRedrawAfterADiscardLoadsDontCareAndDropsTheEarlierStore) {
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    const u64 stores = queue().stores_elided();
    pass({{1, 0, kSide}}, false);
    target->discard_subresource(0, 0, true, false);
    pass({{2, 0, kSide}}, true);
    EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return texel(x, y, 2); }), 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
    EXPECT_GE(queue().stores_elided() - stores, 1u);
}

TEST_F(DiscardMarkerTest, PartialRedrawAfterADiscardKeepsWhatItDrew) {
    // The pass after the discard has the same attachments as the one
    // before: continuing that encoder would end with the dropped store.
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    pass({{1, 0, kSide}}, false);
    target->discard_subresource(0, 0, true, false);
    pass({{2, 0, kSide / 2}}, true);
    const auto image = pixels();
    u32 bad = 0;
    for (u32 y = 0; y < kSide; ++y)
        for (u32 x = 0; x < kSide / 2; ++x) bad += image[y * kSide + x] != texel(x, y, 2);
    EXPECT_EQ(bad, 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
}

TEST_F(DiscardMarkerTest, AnUploadBetweenTheDiscardAndThePassCancelsIt) {
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    pass({{1, 0, kSide}}, false);
    target->discard_subresource(0, 0, true, false);
    std::vector<u32> upload(kSide * kSide);
    for (u32 y = 0; y < kSide; ++y)
        for (u32 x = 0; x < kSide; ++x) upload[y * kSide + x] = texel(x, y, 5);
    ASSERT_TRUE(target->update_region(0, 0, upload.data(), kSide * 4, 0, 0, kSide, kSide));
    pass({{2, 0, kSide / 2}}, true);
    EXPECT_EQ(mismatches(pixels(),
                         [](u32 x, u32 y) { return x < kSide / 2 ? texel(x, y, 2) : texel(x, y, 5); }),
              0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 0u);
}

TEST_F(DiscardMarkerTest, ATransitionOfTheTextureEndsItsDiscard) {
    // D3D12: a discarded target leaves RENDER_TARGET, a shader writes it
    // through a heap window no recorded operation names, and it comes back as
    // a target. The transition is the only thing the queue sees.
    BackendTexture2DDesc od{};
    od.width = od.height = kSide;
    od.mip_levels = od.array_size = 1;
    od.pixel_format = target->desc().pixel_format;
    od.render_target = od.shader_resource = true;
    auto other = device().create_texture_2d(od, nullptr, 0);
    ASSERT_TRUE(other && other->valid());
    enum class Between { Unrelated, Named, Unscoped };
    for (const Between kind : {Between::Unrelated, Between::Named, Between::Unscoped}) {
        SCOPED_TRACE(static_cast<int>(kind));
        (void)pixels();
        const u64 loads = queue().loads_discarded();
        pass({{1, 0, kSide}}, false);
        target->discard_subresource(0, 0, true, false);
        if (kind == Between::Unrelated) device().attachment_transition(other.get());
        if (kind == Between::Named) device().attachment_transition(target.get());
        if (kind == Between::Unscoped) device().attachment_barrier();
        pass({{2, 0, kSide / 2}}, true);
        (void)pixels();
        const bool dropped = kind == Between::Unrelated && device().precise_attachment_transitions();
        EXPECT_EQ(queue().loads_discarded() - loads, dropped ? 1u : 0u);
    }
}

TEST_F(DiscardMarkerTest, ADiscardWhileItsPassIsOpenIsIgnored) {
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    // Discarded between the pass's two draws: the second defines the right
    // half again.
    pass({{1, 0, kSide}, {3, kSide / 2, kSide / 2}}, false,
         [&] { target->discard_subresource(0, 0, true, false); });
    pass({{2, 0, kSide / 2}}, true);
    const auto image = pixels();
    u32 left = 0, right = 0;
    for (u32 y = 0; y < kSide; ++y)
        for (u32 x = 0; x < kSide; ++x) {
            if (x < kSide / 2) left += image[y * kSide + x] != texel(x, y, 2);
            else right += image[y * kSide + x] != texel(x, y, 3);
        }
    EXPECT_EQ(left, 0u);
    EXPECT_EQ(right, 0u) << std::hex << "right half holds 0x" << image[kSide / 2]
                         << ", first draw 0x" << texel(kSide / 2, 0, 1);
    EXPECT_EQ(queue().loads_discarded() - loads, 0u);
}

TEST_F(DiscardMarkerTest, APassInterruptedAfterADiscardLoadsWhatItDrew) {
    // The barrier ends the encoder between the draws: the second one begins
    // the pass again, and only its first begin follows the discard.
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    pass({{1, 0, kSide}}, false);
    target->discard_subresource(0, 0, true, false);
    pass({{2, 0, kSide / 2}, {3, kSide / 2, kSide / 2}}, true, [&] { device().attachment_barrier(); });
    EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return halves(x, y, 2, 3); }), 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
}

TEST_F(DiscardMarkerTest, APassBegunWithUndefinedContentsDoesNotLoadThem) {
    (void)pixels();
    pass({{1, 0, kSide}}, false);
    device().attachment_barrier();
    const u64 loads = queue().loads_discarded();
    undefined = true;
    pass({{2, 0, kSide}}, true);
    EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return texel(x, y, 2); }), 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
}

TEST_F(DiscardMarkerTest, APassBegunWithUndefinedContentsKeepsItsDrawsAcrossABreak) {
    // Alone in its encoder, and carried on in the encoder of the pass before.
    for (const bool alone : {true, false}) {
        SCOPED_TRACE(alone);
        (void)pixels();
        undefined = false;
        pass({{1, 0, kSide}}, false);
        if (alone) device().attachment_barrier();
        const u64 loads = queue().loads_discarded();
        undefined = true;
        pass({{2, 0, kSide / 2}, {3, kSide / 2, kSide / 2}}, true, [&] { device().attachment_barrier(); });
        EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return halves(x, y, 2, 3); }), 0u);
        EXPECT_EQ(queue().loads_discarded() - loads, alone ? 1u : 0u);
    }
}

TEST_F(DiscardMarkerTest, ADepthOnlyDiscardKeepsTheStencilPlane) {
    BackendTexture2DDesc dd{};
    dd.width = dd.height = kSide;
    dd.mip_levels = dd.array_size = 1;
    dd.pixel_format = PixelFormat::D32Float_S8Uint;
    dd.depth_stencil = true;
    auto depth = device().create_texture_2d(dd, nullptr, 0);
    auto with_depth = pipeline(true, 0xD15CA0D1u);
    ASSERT_TRUE(depth && depth->valid() && with_depth);
    ASSERT_TRUE(depth->clear_depth_stencil(0.5f, 7));
    (void)pixels();
    const u64 loads = queue().loads_discarded();
    pass({{1, 0, kSide}}, false, nullptr, depth.get(), with_depth.get());
    depth->discard_subresource(0, 0, true, false);
    pass({{2, 0, kSide}}, true, nullptr, depth.get(), with_depth.get());
    EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return texel(x, y, 2); }), 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
    BackendHeapDesc hd{};
    hd.size = kSide * kSide;
    hd.cpu_visible = hd.buffers_only = true;
    auto download = device().create_heap(hd);
    ASSERT_TRUE(download && download->host_pointer());
    std::memset(download->host_pointer(), 0xEE, hd.size);
    ASSERT_TRUE(device().copy_texture_plane_buffer_region(depth.get(), true, 0, 0, 0, 0, kSide, kSide,
                                                          download->buffer(), 0, kSide, false));
    ASSERT_TRUE(device().wait_idle());
    const auto* stencil = static_cast<const u8*>(download->host_pointer());
    u32 bad = 0;
    for (u32 i = 0; i < kSide * kSide; ++i) bad += stencil[i] != 7;
    EXPECT_EQ(bad, 0u);
}

constexpr u32 kLayers = 6;

/// Attachment layers: a pass over an array target begins at a slice and
/// covers renderTargetArrayLength of them. What one pass stored is undone
/// only by a clear or by discards of every slice of it, and a pass over any
/// of them reads it.
class LayeredStoreTest : public DiscardMarkerTest {
protected:
    void SetUp() override {
        DiscardMarkerTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) return;
        BackendTexture2DDesc td = target->desc();
        td.array_size = kLayers;
        array = device().create_texture_2d(td, nullptr, 0);
        BackendPipelineDesc pdesc{};
        pdesc.vertex_shader_msl = R"(
            #include <metal_stdlib>
            using namespace metal;
            struct main0_out { float4 position [[position]]; uint layer [[render_target_array_index]]; };
            vertex main0_out main0(uint vid [[vertex_id]], uint iid [[instance_id]]) {
                const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
                main0_out out = {};
                out.position = float4(p[vid], 0.5, 1.0);
                out.layer = iid;
                return out;
            }
        )";
        pdesc.fragment_shader_msl = kPattern;
        pdesc.vertex_entry_point = pdesc.fragment_entry_point = "main0";
        pdesc.color_format = pdesc.color_formats[0] = PixelFormat::RGBA8Unorm;
        pdesc.input_primitive_class = BackendPrimitiveClass::Triangle;
        pdesc.cache_key = 0xD15CA0D6u;
        every_layer = device().create_pipeline(pdesc);
        ASSERT_TRUE(array && array->valid() && every_layer && every_layer->valid());
        // Black in memory, whatever a dropped store would leave there.
        ASSERT_TRUE(clear(0, kLayers, {0, 0, 0, 1}));
        for (u32 s = 0; s < kLayers; ++s) ASSERT_EQ(slice(s)[0], 0xFF000000u);
    }

    bool clear(u32 first, u32 count, std::array<float, 4> colour = {1, 0, 0, 1}) {
        return array->clear_render_target_view(colour, PixelFormat::RGBA8Unorm, 0, first, count);
    }

    /// One pass over @p count slices from @p first. A layered one draws every
    /// slice whole; the other draws @p width columns of one.
    void draw(u32 first, u32 count, u32 salt, u32 width = kSide) {
        BackendRenderPassDesc desc{};
        desc.color_targets[0] = array.get();
        desc.color_formats[0] = PixelFormat::RGBA8Unorm;
        desc.color_slices[0] = first;
        desc.color_array_sizes[0] = count;
        desc.preserve_color_contents = true;
        auto open = device().create_render_pass_standalone(desc);
        ASSERT_TRUE(open && open->valid());
        BackendDrawCall c = call(float(salt), 0, width);
        if (count > 1) {
            c.pipeline = every_layer.get();
            c.vertex_buffer = nullptr;
            c.vertex_buffers[0] = nullptr;
            c.instance_count = count;
        }
        ASSERT_TRUE(open->draw(c));
        ASSERT_TRUE(open->end());
    }

    std::vector<u32> slice(u32 index) {
        std::vector<u32> out(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(array->readback_slice(0, index, out.data(), kSide * 4));
        return out;
    }

    void expect_pattern(u32 index, u32 salt) {
        EXPECT_EQ(mismatches(slice(index), [&](u32 x, u32 y) { return texel(x, y, salt); }), 0u) << "slice " << index;
    }

    std::unique_ptr<BackendTexture2D> array;
    std::unique_ptr<BackendPipeline> every_layer;
};

constexpr u32 kRed = 0xFF0000FFu;

TEST_F(LayeredStoreTest, AClearOfOneSliceKeepsTheOthers) {
    for (const u32 cleared : {0u, 2u}) {
        SCOPED_TRACE(cleared);
        draw(0, kLayers, 5 + cleared);
        ASSERT_TRUE(clear(cleared, 1));
        for (u32 s = 0; s < kLayers; ++s) {
            if (s != cleared) expect_pattern(s, 5 + cleared);
        }
        EXPECT_EQ(mismatches(slice(cleared), [](u32, u32) { return kRed; }), 0u);
    }
}

TEST_F(LayeredStoreTest, AClearOfEverySliceDropsTheStore) {
    const u64 stores = queue().stores_elided();
    draw(0, kLayers, 5);
    ASSERT_TRUE(clear(0, kLayers));
    for (u32 s = 0; s < kLayers; ++s) EXPECT_EQ(mismatches(slice(s), [](u32, u32) { return kRed; }), 0u);
    EXPECT_GE(queue().stores_elided() - stores, 1u);
}

TEST_F(LayeredStoreTest, ADiscardOfOneSliceKeepsTheOthers) {
    const u64 loads = queue().loads_discarded();
    draw(0, kLayers, 5);
    array->discard_subresource(0, 0, true, false);
    draw(0, 1, 9);
    expect_pattern(0, 9);
    for (u32 s = 1; s < kLayers; ++s) expect_pattern(s, 5);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
}

TEST_F(LayeredStoreTest, ALayeredPassLoadsWhatADiscardOfOneSliceLeft) {
    draw(0, kLayers, 5);
    (void)slice(0);
    const u64 loads = queue().loads_discarded();
    array->discard_subresource(0, 0, true, false);
    // Two instances: slices 0 and 1 are drawn, the others are only attached.
    BackendRenderPassDesc desc{};
    desc.color_targets[0] = array.get();
    desc.color_formats[0] = PixelFormat::RGBA8Unorm;
    desc.color_array_sizes[0] = kLayers;
    desc.preserve_color_contents = true;
    auto open = device().create_render_pass_standalone(desc);
    ASSERT_TRUE(open && open->valid());
    BackendDrawCall c = call(8, 0, kSide);
    c.pipeline = every_layer.get();
    c.vertex_buffer = nullptr;
    c.vertex_buffers[0] = nullptr;
    c.instance_count = 2;
    ASSERT_TRUE(open->draw(c));
    ASSERT_TRUE(open->end());
    for (u32 s = 0; s < kLayers; ++s) expect_pattern(s, s < 2 ? 8 : 5);
    EXPECT_EQ(queue().loads_discarded() - loads, 0u);
}

TEST_F(LayeredStoreTest, ALayeredPassUsesUpTheDiscardOfAMiddleSlice) {
    const u64 loads = queue().loads_discarded();
    array->discard_subresource(0, 3, true, false);
    draw(0, kLayers, 5);
    draw(3, 1, 7, kSide / 2);
    EXPECT_EQ(mismatches(slice(3), [](u32 x, u32 y) { return halves(x, y, 7, 5); }), 0u);
    EXPECT_EQ(queue().loads_discarded() - loads, 0u);
}

TEST_F(LayeredStoreTest, DiscardsOfEverySliceDropTheStoreAndTheLoad) {
    const u64 loads = queue().loads_discarded();
    const u64 stores = queue().stores_elided();
    draw(0, kLayers, 5);
    for (u32 s = 0; s < kLayers; ++s) array->discard_subresource(0, s, true, false);
    draw(0, kLayers, 6);
    for (u32 s = 0; s < kLayers; ++s) expect_pattern(s, 6);
    EXPECT_EQ(queue().loads_discarded() - loads, 1u);
    EXPECT_GE(queue().stores_elided() - stores, 1u);
}

TEST_F(LayeredStoreTest, APassOverAMiddleSliceReadsTheLayeredStore) {
    // It copies what slice 3 holds into the target (framebuffer fetch); the
    // clear of every slice after it must not undo the store it loaded.
    BackendPipelineDesc pdesc{};
    pdesc.vertex_shader_msl = kFullScreen;
    pdesc.fragment_shader_msl = R"(
        #include <metal_stdlib>
        using namespace metal;
        struct Out { float4 copy [[color(0)]]; float4 held [[color(1)]]; };
        fragment Out main0(float4 held [[color(1)]]) { return {held, held}; }
    )";
    pdesc.vertex_entry_point = pdesc.fragment_entry_point = "main0";
    pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
    pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
    pdesc.color_format = pdesc.color_formats[0] = pdesc.color_formats[1] = PixelFormat::RGBA8Unorm;
    pdesc.cache_key = 0xD15CA0D7u;
    auto fetch = device().create_pipeline(pdesc);
    ASSERT_TRUE(fetch && fetch->valid());
    draw(0, kLayers, 5);
    BackendRenderPassDesc desc{};
    desc.color_targets[0] = target.get();
    desc.color_targets[1] = array.get();
    desc.color_formats[0] = desc.color_formats[1] = PixelFormat::RGBA8Unorm;
    desc.color_slices[1] = 3;
    desc.preserve_color_contents = true;
    auto open = device().create_render_pass_standalone(desc);
    ASSERT_TRUE(open && open->valid());
    BackendDrawCall c = call(0, 0, kSide);
    c.pipeline = fetch.get();
    ASSERT_TRUE(open->draw(c));
    ASSERT_TRUE(open->end());
    ASSERT_TRUE(clear(0, kLayers));
    EXPECT_EQ(mismatches(pixels(), [](u32 x, u32 y) { return texel(x, y, 5); }), 0u);
}

}  // namespace
