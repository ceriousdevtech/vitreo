// SPDX-License-Identifier: LGPL-2.1-only
//
// Textures placed in a GPU-private heap (D3D12 CreatePlacedResource) keep
// Apple lossless compression, as committed textures do, and still honour the
// D3D12 aliasing contract (Learn, "Memory aliasing and data inheritance"):
//
//  - "the entire resource description must be identical" for two textures
//    at the same offset to inherit data: the second sees what the first wrote;
//  - after another resource on the same memory was used, a render target is
//    initialized by "A Clear operation", "A DiscardResource operation" or a
//    full copy, and from then on reads back exactly what was written.
//
// The pattern varies per texel so the hardware cannot store it as one
// constant block; 256x256 is far above any tile or compression block.

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_device.hpp"

#include <array>
#include <cstring>
#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kSide = 256;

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

// Each channel is k/255 for an integer k, so RGBA8Unorm stores k exactly.
// salt changes the pattern, so two passes leave different bytes.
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

u32 pattern_texel(u32 x, u32 y, u32 s) {
    const u32 r = (x * 7u + y * 3u + s) & 255u;
    const u32 g = (x ^ y ^ s) & 255u;
    const u32 b = (x * y + s) & 255u;
    return r | (g << 8) | (b << 16) | (255u << 24);  // RGBA8 in memory
}

class PlacedTextureCompressionTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available() ||
            !device().supports_placement_heaps()) {
            GTEST_SKIP() << "no Metal placement heaps";
        }
        static const float positions[]{-1, -1, 3, -1, -1, 3};
        BackendBufferDesc vb{};
        vb.byte_width = sizeof(positions);
        vb.vertex_buffer = true;
        vertices = device().create_buffer(vb, positions);
        BackendHeapDesc hd{};
        hd.size = 4u * 1024u * 1024u;
        heap = device().create_heap(hd);
        ASSERT_TRUE(vertices && heap && heap->valid());
        rgba8 = pipeline(PixelFormat::RGBA8Unorm, 0x9A11C0DEu);
        rgba16f = pipeline(PixelFormat::RGBA16Float, 0x9A11C0DFu);
        ASSERT_TRUE(rgba8 && rgba16f);
    }

    static GraphicsBackendDevice& device() { return MetalDevice::instance(); }

    std::unique_ptr<BackendPipeline> pipeline(PixelFormat format, u32 key) {
        BackendPipelineDesc pdesc{};
        pdesc.vertex_shader_msl = kFullScreen;
        pdesc.fragment_shader_msl = kPattern;
        pdesc.vertex_entry_point = "main0";
        pdesc.fragment_entry_point = "main0";
        pdesc.vertex_attributes = {{0, 0, BackendVertexFormat::Float2, 0}};
        pdesc.vertex_stride = pdesc.vertex_buffer_strides[0] = 8;
        pdesc.color_format = format;
        pdesc.cache_key = key;
        auto made = device().create_pipeline(pdesc);
        EXPECT_TRUE(made && made->valid());
        return made;
    }

    /// A render target placed at @p offset of the heap.
    std::unique_ptr<BackendTexture2D> placed(PixelFormat format, u64 offset,
                                             u32 side = kSide) {
        BackendTexture2DDesc td{};
        td.width = td.height = side;
        td.mip_levels = td.array_size = 1;
        td.pixel_format = format;
        td.render_target = true;
        td.shader_resource = true;
        td.heap = heap.get();
        td.heap_offset = offset;
        auto made = device().create_texture_2d(td, nullptr, 0);
        EXPECT_TRUE(made && made->valid());
        return made;
    }

    /// One pass drawing the pattern with @p salt over @p target, its
    /// contents kept (load) or discarded (D3D12 DiscardResource), the draw
    /// limited to columns [0, @p width).
    void draw(BackendTexture2D* target, BackendPipeline* pipe, float salt,
              bool preserve, u32 width = kSide) {
        BackendRenderPassDesc pass_desc{};
        pass_desc.color_targets[0] = target;
        pass_desc.color_formats[0] = target->desc().pixel_format;
        pass_desc.preserve_color_contents = preserve;
        auto open = device().create_render_pass_standalone(pass_desc);
        ASSERT_TRUE(open && open->valid());
        const float constants[4]{salt, 0, 0, 0};
        BackendDrawCall call{};
        call.pipeline = pipe;
        call.fragment_constants = constants;
        call.fragment_constants_size = sizeof(constants);
        call.topology = BackendPrimitiveTopology::TriangleList;
        call.vertex_count = 3;
        call.vertex_buffer = vertices.get();
        call.vertex_buffers[0] = vertices.get();
        const float side = static_cast<float>(target->desc().width);
        call.viewport = {0, 0, side, side, 0, 1};
        call.scissor_enabled = width != kSide;
        call.scissor = {0, 0, static_cast<int>(width),
                        static_cast<int>(target->desc().height)};
        ASSERT_TRUE(open->draw(call));
        ASSERT_TRUE(open->end());
    }

    /// A CPU-visible buffer heap a copy lands in, poisoned first.
    static std::unique_ptr<BackendHeap> readback_heap() {
        BackendHeapDesc hd{};
        hd.size = kSide * kSide * 4;
        hd.cpu_visible = hd.buffers_only = true;
        auto made = device().create_heap(hd);
        if (!made || made->host_pointer() == nullptr) return nullptr;
        std::memset(made->host_pointer(), 0xEE, hd.size);
        return made;
    }

    std::vector<u32> pixels(BackendTexture2D* texture) {
        std::vector<u32> out(kSide * kSide, 0xDEADBEEFu);
        EXPECT_TRUE(texture->readback(0, out.data(), kSide * 4));
        return out;
    }

    /// Texels that differ from @p expect(x, y).
    template <typename F>
    static u32 mismatches(const std::vector<u32>& image, F expect) {
        u32 bad = 0;
        for (u32 y = 0; y < kSide; ++y) {
            for (u32 x = 0; x < kSide; ++x) {
                if (image[y * kSide + x] != expect(x, y)) ++bad;
            }
        }
        return bad;
    }

    void TearDown() override {
        // Placed textures go before the heap they live in.
        rgba8.reset();
        rgba16f.reset();
    }

    std::unique_ptr<BackendBuffer> vertices;
    std::unique_ptr<BackendHeap> heap;
    std::unique_ptr<BackendPipeline> rgba8, rgba16f;
};

TEST_F(PlacedTextureCompressionTest, PrivateHeapTexturesKeepGpuOptimizedContents) {
    auto texture = placed(PixelFormat::RGBA8Unorm, 0);
    ASSERT_TRUE(texture);
    id<MTLTexture> native = (__bridge id<MTLTexture>)
        static_cast<MetalBackendTexture2D*>(texture.get())->native_handle();
    ASSERT_NE(native, nil);
    EXPECT_EQ(native.storageMode, MTLStorageModePrivate);
    EXPECT_TRUE(native.allowGPUOptimizedContents);
}

TEST_F(PlacedTextureCompressionTest, IdenticalDescriptionsAtOneOffsetInheritData) {
    // Learn: data inheritance by "locating two textures with identical
    // resource properties at the same offset in a shared heap".
    auto first = placed(PixelFormat::RGBA8Unorm, 0);
    auto second = placed(PixelFormat::RGBA8Unorm, 0);
    ASSERT_TRUE(first && second);
    draw(first.get(), rgba8.get(), 11.0f, false);
    device().attachment_barrier(second.get());
    EXPECT_EQ(mismatches(pixels(second.get()),
                         [](u32 x, u32 y) { return pattern_texel(x, y, 11); }),
              0u);
}

TEST_F(PlacedTextureCompressionTest, ClearInitializesATextureAnotherAliasOverwrote) {
    auto texture = placed(PixelFormat::RGBA8Unorm, 0);
    // A different description over the same bytes (and past them).
    auto other = placed(PixelFormat::RGBA16Float, 0);
    ASSERT_TRUE(texture && other);
    draw(texture.get(), rgba8.get(), 5.0f, false);
    device().attachment_barrier(other.get());
    draw(other.get(), rgba16f.get(), 77.0f, false);
    device().attachment_barrier(texture.get());
    // "A Clear operation" first, then a draw over the left half.
    const std::array<float, 4> clear{51.0f / 255, 102.0f / 255,
                                     153.0f / 255, 1.0f};
    ASSERT_TRUE(texture->clear_render_target(clear));
    draw(texture.get(), rgba8.get(), 9.0f, true, kSide / 2);
    const u32 cleared = 51u | (102u << 8) | (153u << 16) | (255u << 24);
    EXPECT_EQ(mismatches(pixels(texture.get()),
                         [&](u32 x, u32 y) {
                             return x < kSide / 2 ? pattern_texel(x, y, 9)
                                                  : cleared;
                         }),
              0u);
}

TEST_F(PlacedTextureCompressionTest, DiscardThenFullDrawInitializesATextureAnotherAliasOverwrote) {
    auto texture = placed(PixelFormat::RGBA8Unorm, 0);
    auto other = placed(PixelFormat::RGBA16Float, 0, kSide / 2);
    ASSERT_TRUE(texture && other);
    draw(texture.get(), rgba8.get(), 3.0f, false);
    device().attachment_barrier(other.get());
    draw(other.get(), rgba16f.get(), 200.0f, false);
    device().attachment_barrier(texture.get());
    // "A DiscardResource operation": the pass does not load, and every texel
    // is drawn.
    draw(texture.get(), rgba8.get(), 41.0f, false);
    EXPECT_EQ(mismatches(pixels(texture.get()),
                         [](u32 x, u32 y) { return pattern_texel(x, y, 41); }),
              0u);
}

/// Fills @p other (a different description over the same bytes) so the
/// memory under a texture placed at offset 0 no longer holds its contents.
#define OVERWRITE_WITH(other)                                         \
    do {                                                              \
        device().attachment_barrier((other));                         \
        draw((other), rgba16f.get(), 123.0f, false);                  \
    } while (0)

TEST_F(PlacedTextureCompressionTest, NonRenderTargetIsInitializedByAFullUploadAndCopiesOutNativeBytes) {
    // Learn: a write to an invalidated texture without RENDER_TARGET or
    // DEPTH_STENCIL is defined when "The write is a copy or clear operation
    // to an entire subresource". The copy out to a buffer (CopyTextureRegion
    // to a placed footprint) is the texture's native bytes.
    BackendTexture2DDesc td{};
    td.width = td.height = kSide;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.shader_resource = true;
    td.heap = heap.get();
    td.heap_offset = 0;
    auto texture = device().create_texture_2d(td, nullptr, 0);
    auto other = placed(PixelFormat::RGBA16Float, 0);
    ASSERT_TRUE(texture && texture->valid() && other);
    OVERWRITE_WITH(other.get());
    device().attachment_barrier(texture.get());
    std::vector<u32> upload(kSide * kSide);
    for (u32 y = 0; y < kSide; ++y)
        for (u32 x = 0; x < kSide; ++x) upload[y * kSide + x] = pattern_texel(x, y, 17);
    ASSERT_TRUE(texture->update_region(0, 0, upload.data(), kSide * 4, 0, 0, kSide, kSide));
    EXPECT_EQ(mismatches(pixels(texture.get()),
                         [](u32 x, u32 y) { return pattern_texel(x, y, 17); }),
              0u);
    auto download = readback_heap();
    ASSERT_TRUE(download);
    ASSERT_TRUE(device().copy_texture_buffer_region(texture.get(), 0, 0, 0, 0, kSide, kSide,
                                                    download->buffer(), 0, kSide * 4, false));
    ASSERT_TRUE(device().wait_idle());
    std::vector<u32> bytes(kSide * kSide);
    std::memcpy(bytes.data(), download->host_pointer(), bytes.size() * 4);
    EXPECT_EQ(mismatches(bytes, [](u32 x, u32 y) { return pattern_texel(x, y, 17); }), 0u);
}

TEST_F(PlacedTextureCompressionTest, FullCopyInitializesARenderTargetAnotherAliasOverwrote) {
    // "A Copy operation; for example ... CopyResource".
    auto texture = placed(PixelFormat::RGBA8Unorm, 0);
    auto other = placed(PixelFormat::RGBA16Float, 0);
    BackendTexture2DDesc sd = texture->desc();
    sd.heap = nullptr;
    sd.heap_offset = 0;
    auto source = device().create_texture_2d(sd, nullptr, 0);
    ASSERT_TRUE(texture && other && source && source->valid());
    draw(source.get(), rgba8.get(), 29.0f, false);
    OVERWRITE_WITH(other.get());
    device().attachment_barrier(texture.get());
    ASSERT_TRUE(device().copy_texture_2d(texture.get(), source.get()));
    EXPECT_EQ(mismatches(pixels(texture.get()),
                         [](u32 x, u32 y) { return pattern_texel(x, y, 29); }),
              0u);
}

TEST_F(PlacedTextureCompressionTest, DepthTargetIsInitializedByAClearAfterAnotherAlias) {
    BackendTexture2DDesc td{};
    td.width = td.height = kSide;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::D32Float;
    td.depth_stencil = true;
    td.shader_resource = true;
    td.heap = heap.get();
    td.heap_offset = 0;
    auto depth = device().create_texture_2d(td, nullptr, 0);
    auto other = placed(PixelFormat::RGBA16Float, 0);
    ASSERT_TRUE(depth && depth->valid() && other);
    ASSERT_TRUE(depth->clear_depth_stencil(0.75f, 0));
    OVERWRITE_WITH(other.get());
    device().attachment_barrier(depth.get());
    ASSERT_TRUE(depth->clear_depth_stencil(0.375f, 0));
    auto download = readback_heap();
    ASSERT_TRUE(download);
    ASSERT_TRUE(device().copy_texture_plane_buffer_region(depth.get(), false, 0, 0, 0, 0, kSide,
                                                          kSide, download->buffer(), 0, kSide * 4,
                                                          false));
    ASSERT_TRUE(device().wait_idle());
    std::vector<float> texels(kSide * kSide);
    std::memcpy(texels.data(), download->host_pointer(), texels.size() * 4);
    u32 bad = 0;
    for (float v : texels) bad += v != 0.375f;
    EXPECT_EQ(bad, 0u);
}

TEST_F(PlacedTextureCompressionTest, MultisampleTargetIsInitializedByAClearAfterAnotherAlias) {
    BackendTexture2DDesc td{};
    td.width = td.height = kSide;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = true;
    td.shader_resource = true;
    td.sample_count = 4;
    td.heap = heap.get();
    td.heap_offset = 0;
    auto msaa = device().create_texture_2d(td, nullptr, 0);
    auto other = placed(PixelFormat::RGBA16Float, 0);
    BackendTexture2DDesc rd = td;
    rd.sample_count = 1;
    rd.heap = nullptr;
    auto resolved = device().create_texture_2d(rd, nullptr, 0);
    ASSERT_TRUE(msaa && msaa->valid() && other && resolved && resolved->valid());
    OVERWRITE_WITH(other.get());
    device().attachment_barrier(msaa.get());
    const std::array<float, 4> clear{204.0f / 255, 17.0f / 255, 68.0f / 255, 1.0f};
    ASSERT_TRUE(msaa->clear_render_target(clear));
    ASSERT_TRUE(device().resolve_texture_2d(resolved.get(), 0, 0, msaa.get(), 0, 0,
                                            PixelFormat::RGBA8Unorm));
    const u32 expect = 204u | (17u << 8) | (68u << 16) | (255u << 24);
    EXPECT_EQ(mismatches(pixels(resolved.get()), [&](u32, u32) { return expect; }), 0u);
}

TEST_F(PlacedTextureCompressionTest, CpuVisibleHeapTexturesKeepPlainContents) {
    // Map / WriteToSubresource address a CPU-visible heap's bytes directly.
    BackendHeapDesc hd{};
    hd.size = 4u * 1024u * 1024u;
    hd.cpu_visible = true;
    auto shared_heap = device().create_heap(hd);
    ASSERT_TRUE(shared_heap && shared_heap->valid());
    BackendTexture2DDesc td{};
    td.width = td.height = kSide;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.shader_resource = true;
    td.heap = shared_heap.get();
    td.heap_offset = 0;
    auto texture = device().create_texture_2d(td, nullptr, 0);
    if (!texture || !texture->valid()) GTEST_SKIP() << "no textures in CPU-visible heaps";
    id<MTLTexture> native = (__bridge id<MTLTexture>)
        static_cast<MetalBackendTexture2D*>(texture.get())->native_handle();
    ASSERT_NE(native, nil);
    EXPECT_NE(native.storageMode, MTLStorageModePrivate);
    EXPECT_FALSE(native.allowGPUOptimizedContents);
}

TEST_F(PlacedTextureCompressionTest, SizeAnswersAreMetalsEachTimeAndPerShape) {
    // The answers are kept (metal_texture.mm, PlacementCache): asked again,
    // after shapes that differ in one property, each is still what Metal
    // says about the texture that gets placed.
    struct Shape {
        PixelFormat format;
        u32 width, height, mips, layers;
        bool target;
    };
    constexpr Shape shapes[] = {
        {PixelFormat::RGBA8Unorm, 256, 256, 1, 1, false}, {PixelFormat::RGBA8Unorm, 256, 256, 1, 1, true},
        {PixelFormat::RGBA8Unorm, 512, 256, 1, 1, false}, {PixelFormat::RGBA8Unorm, 256, 512, 1, 1, false},
        {PixelFormat::RGBA8Unorm, 256, 256, 9, 1, false}, {PixelFormat::RGBA8Unorm, 256, 256, 1, 3, false},
        {PixelFormat::BC1_RGBA, 256, 256, 9, 1, false},   {PixelFormat::BC7_RGBAUnorm, 256, 256, 9, 1, false},
    };
    BackendHeapDesc hd{};
    hd.size = 4u * 1024u * 1024u;
    hd.cpu_visible = true;
    auto shared_heap = device().create_heap(hd);
    ASSERT_TRUE(shared_heap && shared_heap->valid());
    for (int round = 0; round < 2; ++round) {
        for (const Shape& shape : shapes) {
            for (const BackendHeapStorage storage : {BackendHeapStorage::Private, BackendHeapStorage::Shared}) {
                BackendTexture2DDesc td{};
                td.width = shape.width;
                td.height = shape.height;
                td.mip_levels = shape.mips;
                td.array_size = shape.layers;
                td.pixel_format = shape.format;
                td.shader_resource = true;
                td.render_target = shape.target;
                u64 size = 0, alignment = 0;
                ASSERT_TRUE(device().heap_texture_placement(td, size, alignment, storage));
                td.heap = storage == BackendHeapStorage::Private ? heap.get() : shared_heap.get();
                auto made = device().create_texture_2d(td, nullptr, 0);
                ASSERT_TRUE(made && made->valid());
                id<MTLTexture> native = (__bridge id<MTLTexture>)
                    static_cast<MetalBackendTexture2D*>(made.get())->native_handle();
                MTLTextureDescriptor* same = [[MTLTextureDescriptor alloc] init];
                same.textureType = native.textureType;
                same.pixelFormat = native.pixelFormat;
                same.width = native.width;
                same.height = native.height;
                same.mipmapLevelCount = native.mipmapLevelCount;
                same.arrayLength = native.arrayLength;
                same.usage = native.usage;
                same.resourceOptions = native.resourceOptions;
                same.allowGPUOptimizedContents = native.allowGPUOptimizedContents;
                const MTLSizeAndAlign metal = [native.device heapTextureSizeAndAlignWithDescriptor:same];
                EXPECT_EQ(size, metal.size) << shape.width << "x" << shape.height << " round " << round;
                EXPECT_EQ(alignment, metal.align);
            }
        }
    }
}

#undef OVERWRITE_WITH

}  // namespace
