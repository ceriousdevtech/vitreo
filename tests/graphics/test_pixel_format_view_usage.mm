// SPDX-License-Identifier: LGPL-2.1-only
//
// MTLTextureUsagePixelFormatView only where a view may reinterpret the
// format. The flag turns Apple lossless compression off (measured: a
// load/store pass and a sampling pass each ~5-6x the bandwidth), and Metal
// makes a view of a texture's own format -- any texture type, level window,
// slice window and swizzle -- or of its sRGB twin without it (Metal
// validation layer, macOS 26). So:
//
//  - a typed texture with mips and slices is created without the flag and
//    keeps GPU-optimized contents, and every same-format view kind of it
//    (mip window, one slice, cube face, swizzle, sRGB twin) is made;
//  - a view that would reinterpret a typed texture's format fails
//    (no native handle) instead of reaching Metal;
//  - a typeless texture (pixel_format_view) and a UAV texture keep the flag,
//    and their reinterpreting views are made.

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_texture.hpp"

#include <memory>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

class PixelFormatViewUsageTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (!MetalDevice::instance().available()) GTEST_SKIP() << "no Metal device";
    }

    static std::unique_ptr<BackendTexture2D> texture(PixelFormat format, unsigned mips,
                                                     unsigned slices, bool typeless = false,
                                                     bool uav = false, bool cube = false) {
        BackendTexture2DDesc td{};
        td.width = td.height = 64;
        td.mip_levels = mips;
        td.array_size = slices;
        td.pixel_format = format;
        td.shader_resource = true;
        td.render_target = !uav;
        td.unordered_access = uav;
        td.pixel_format_view = typeless;
        td.cube = cube;
        auto made = MetalDevice::instance().create_texture_2d(td, nullptr, 0);
        EXPECT_TRUE(made && made->valid());
        return made;
    }

    static id<MTLTexture> native(BackendTexture2D* t) {
        return (__bridge id<MTLTexture>)static_cast<MetalBackendTexture2D*>(t)->native_handle();
    }

    static id<MTLTexture> view(BackendTexture2D* t, const BackendTextureViewDesc& v) {
        return (__bridge id<MTLTexture>)static_cast<MetalBackendTexture2D*>(t)
            ->native_shader_handle(v, true);
    }
};

TEST_F(PixelFormatViewUsageTest, TypedMippedArrayTexturesHaveNoPixelFormatViewAndStayCompressible) {
    auto t = texture(PixelFormat::RGBA8Unorm, 4, 3);
    ASSERT_TRUE(t);
    id<MTLTexture> n = native(t.get());
    ASSERT_NE(n, nil);
    EXPECT_EQ(n.usage & MTLTextureUsagePixelFormatView, 0u);
    EXPECT_TRUE(n.allowGPUOptimizedContents);
}

TEST_F(PixelFormatViewUsageTest, EverySameFormatViewKindIsMadeWithoutTheFlag) {
    auto t = texture(PixelFormat::RGBA8Unorm, 4, 3);
    ASSERT_TRUE(t);
    BackendTextureViewDesc mips{};
    mips.dimension = BackendTextureViewDimension::Texture2DArray;
    mips.most_detailed_mip = 1;
    mips.mip_levels = 2;
    mips.array_size = 3;
    id<MTLTexture> a = view(t.get(), mips);
    ASSERT_NE(a, nil);
    EXPECT_EQ(a.mipmapLevelCount, 2u);
    EXPECT_EQ(a.pixelFormat, MTLPixelFormatRGBA8Unorm);

    BackendTextureViewDesc slice{};
    slice.dimension = BackendTextureViewDimension::Texture2D;
    slice.first_array_slice = 2;
    slice.array_size = 1;
    slice.mip_levels = 1;
    id<MTLTexture> b = view(t.get(), slice);
    ASSERT_NE(b, nil);
    EXPECT_EQ(b.textureType, MTLTextureType2D);

    BackendTextureViewDesc swizzled = slice;
    swizzled.swizzle = BackendViewSwizzle::R001;
    id<MTLTexture> c = view(t.get(), swizzled);
    ASSERT_NE(c, nil);
    EXPECT_EQ(c.swizzle.green, MTLTextureSwizzleZero);

    BackendTextureViewDesc srgb = mips;
    srgb.pixel_format = PixelFormat::RGBA8Unorm_sRGB;
    id<MTLTexture> d = view(t.get(), srgb);
    ASSERT_NE(d, nil);
    EXPECT_EQ(d.pixelFormat, MTLPixelFormatRGBA8Unorm_sRGB);

    auto cube = texture(PixelFormat::RGBA16Float, 3, 6, false, false, true);
    ASSERT_TRUE(cube);
    EXPECT_EQ(native(cube.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    BackendTextureViewDesc face{};
    face.dimension = BackendTextureViewDimension::Texture2D;
    face.first_array_slice = 4;
    face.array_size = 1;
    face.mip_levels = 1;
    EXPECT_NE(view(cube.get(), face), nil);
    BackendTextureViewDesc whole{};
    whole.dimension = BackendTextureViewDimension::TextureCube;
    whole.most_detailed_mip = 1;
    whole.mip_levels = 2;
    EXPECT_NE(view(cube.get(), whole), nil);
}

TEST_F(PixelFormatViewUsageTest, AReinterpretingViewOfATypedTextureFailsHonestly) {
    auto t = texture(PixelFormat::RGBA8Unorm, 4, 1);
    ASSERT_TRUE(t);
    BackendTextureViewDesc uint_view{};
    uint_view.pixel_format = PixelFormat::RGBA8Uint;
    uint_view.mip_levels = 1;
    EXPECT_EQ(view(t.get(), uint_view), nil);
}

// A UAV of a fully typed format no longer takes the flag (VITREO_METAL_UAV_
// COMPRESSION: its clear goes through a view of its own format), so a
// reinterpreting view of it fails, as D3D forbids it anyway; an
// R32_FLOAT UAV keeps it for the R32_UINT atomic view.
TEST_F(PixelFormatViewUsageTest, TypelessTexturesKeepTheFlagAndTheirReinterpretingViews) {
    auto typeless = texture(PixelFormat::RGBA8Unorm, 4, 1, true);
    auto uav = texture(PixelFormat::RGBA8Unorm, 1, 1, false, true);
    auto atomic = texture(PixelFormat::R32Float, 1, 1, false, true);
    ASSERT_TRUE(typeless && uav && atomic);
    EXPECT_NE(native(typeless.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    EXPECT_EQ(native(uav.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    EXPECT_NE(native(atomic.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    BackendTextureViewDesc uint_view{};
    uint_view.pixel_format = PixelFormat::RGBA8Uint;
    uint_view.mip_levels = 1;
    id<MTLTexture> v = view(typeless.get(), uint_view);
    ASSERT_NE(v, nil);
    EXPECT_EQ(v.pixelFormat, MTLPixelFormatRGBA8Uint);
    EXPECT_EQ(view(uav.get(), uint_view), nil);
    BackendTextureViewDesc r32u{};
    r32u.pixel_format = PixelFormat::R32Uint;
    r32u.mip_levels = 1;
    EXPECT_NE(view(atomic.get(), r32u), nil);
}

TEST_F(PixelFormatViewUsageTest, AddUsageReplacesStorageKeepingEveryMip) {
    auto t = texture(PixelFormat::RGBA8Unorm, 3, 1);
    ASSERT_TRUE(t);
    std::vector<u32> mip0(64 * 64), mip1(32 * 32);
    for (u32 i = 0; i < mip0.size(); ++i) mip0[i] = 0xFF000000u | (i * 2654435761u >> 8);
    for (u32 i = 0; i < mip1.size(); ++i) mip1[i] = 0xFF000000u | (i * 40503u);
    ASSERT_TRUE(t->update_region(0, 0, mip0.data(), 64 * 4, 0, 0, 64, 64));
    ASSERT_TRUE(t->update_region(1, 0, mip1.data(), 32 * 4, 0, 0, 32, 32));
    id<MTLTexture> before = native(t.get());
    BackendTextureViewDesc v{};
    v.most_detailed_mip = 1;
    v.mip_levels = 1;
    id<MTLTexture> old_view = view(t.get(), v);
    ASSERT_NE(old_view, nil);
    EXPECT_EQ(t->storage_generation(), 0u);

    ASSERT_TRUE(t->add_usage(false, true));
    id<MTLTexture> after = native(t.get());
    EXPECT_NE(after, before);
    EXPECT_EQ(t->storage_generation(), 1u);
    EXPECT_TRUE(t->desc().unordered_access);
    EXPECT_NE(after.usage & MTLTextureUsageShaderWrite, 0u);
    EXPECT_NE(after.usage & MTLTextureUsagePixelFormatView, 0u);
    // Views are of the new storage.
    id<MTLTexture> new_view = view(t.get(), v);
    ASSERT_NE(new_view, nil);
    EXPECT_EQ(new_view.parentTexture, after);
    std::vector<u32> back0(64 * 64), back1(32 * 32);
    ASSERT_TRUE(t->readback(0, back0.data(), 64 * 4));
    ASSERT_TRUE(t->readback(1, back1.data(), 32 * 4));
    EXPECT_EQ(back0, mip0);
    EXPECT_EQ(back1, mip1);
    // Already capable: nothing changes.
    EXPECT_TRUE(t->add_usage(true, true));
    EXPECT_EQ(t->storage_generation(), 1u);
}

TEST_F(PixelFormatViewUsageTest, AddUsageRefusesStorageOthersAlsoName) {
    BackendHeapDesc hd{};
    hd.size = 1u << 20;
    auto heap = MetalDevice::instance().create_heap(hd);
    ASSERT_TRUE(heap && heap->valid());
    BackendTexture2DDesc td{};
    td.width = td.height = 64;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = td.shader_resource = true;
    td.heap = heap.get();
    auto placed = MetalDevice::instance().create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(placed && placed->valid());
    EXPECT_FALSE(placed->add_usage(false, true));
    EXPECT_EQ(placed->storage_generation(), 0u);
    EXPECT_FALSE(placed->desc().unordered_access);
    placed.reset();
}

TEST_F(PixelFormatViewUsageTest, DepthOnlyTexturesNeedNoFlagButStencilViewsDo) {
    BackendTexture2DDesc td{};
    td.width = td.height = 64;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::D32Float;
    td.depth_stencil = true;
    td.shader_resource = true;
    auto depth = MetalDevice::instance().create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(depth && depth->valid());
    EXPECT_EQ(native(depth.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    EXPECT_TRUE(native(depth.get()).allowGPUOptimizedContents);
    // A D3D depth SRV: the storage format, (d, 0, 0, 1).
    BackendTextureViewDesc srv{};
    srv.dimension = BackendTextureViewDimension::Texture2D;
    srv.swizzle = BackendViewSwizzle::R001;
    srv.mip_levels = 1;
    id<MTLTexture> v = view(depth.get(), srv);
    ASSERT_NE(v, nil);
    EXPECT_EQ(v.pixelFormat, MTLPixelFormatDepth32Float);

    td.pixel_format = PixelFormat::D32Float_S8Uint;
    auto plain = MetalDevice::instance().create_texture_2d(td, nullptr, 0);
    td.pixel_format_view = true;
    auto viewable = MetalDevice::instance().create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(plain && viewable);
    BackendTextureViewDesc stencil{};
    stencil.pixel_format = PixelFormat::X32_Stencil8;
    stencil.mip_levels = 1;
    EXPECT_EQ(view(plain.get(), stencil), nil);
    EXPECT_NE(view(viewable.get(), stencil), nil);
}

// A resolve in the sRGB twin of the storage format needs no flag; one in any
// other format is refused without it.
TEST_F(PixelFormatViewUsageTest, ResolvesInTheSrgbTwinNeedNoPixelFormatView) {
    BackendTexture2DDesc td{};
    td.width = td.height = 16;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::BGRA8Unorm;
    td.shader_resource = td.render_target = true;
    auto& device = MetalDevice::instance();
    auto resolved = device.create_texture_2d(td, nullptr, 0);
    td.sample_count = 4;
    auto samples = device.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(resolved && resolved->valid() && samples && samples->valid());
    EXPECT_EQ(native(resolved.get()).usage & MTLTextureUsagePixelFormatView, 0u);
    ASSERT_TRUE(samples->clear_render_target({0.0f, 1.0f, 0.0f, 1.0f}));
    const auto resolve = [&](PixelFormat format) {
        return device.resolve_texture_2d(resolved.get(), 0, 0, samples.get(), 0, 0, format);
    };
    EXPECT_TRUE(resolve(PixelFormat::BGRA8Unorm));
    EXPECT_TRUE(resolve(PixelFormat::BGRA8Unorm_sRGB));
    EXPECT_FALSE(resolve(PixelFormat::RGBA8Unorm));
    std::vector<u32> texels(16 * 16);
    ASSERT_TRUE(resolved->readback_slice(0, 0, reinterpret_cast<u8*>(texels.data()), 16 * 4));
    for (const u32 v : texels) ASSERT_EQ(v, 0xFF00FF00u);
}

// What the [metal-rt] line says of a texture, against the driver's own answer
// where the texture gives one.
TEST_F(PixelFormatViewUsageTest, LosslessRuleMatchesTheDriver) {
    constexpr MTLTextureUsage kTarget = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    constexpr MTLTextureUsage kView = MTLTextureUsagePixelFormatView;
    constexpr MTLTextureUsage kWrite = MTLTextureUsageShaderWrite;
    struct Case {
        MTLPixelFormat format;
        MTLTextureUsage usage;
        NSUInteger side;
        bool optimized;
        bool lossless;
    };
    const Case cases[] = {
        {MTLPixelFormatBGRA8Unorm, kTarget, 64, true, true},
        {MTLPixelFormatBGRA8Unorm, kTarget | kView, 64, true, false},
        {MTLPixelFormatRGBA16Float, kTarget, 64, true, true},
        {MTLPixelFormatRGBA16Float, kTarget | kWrite, 64, true, false},
        {MTLPixelFormatR32Float, kTarget | kWrite | kView, 64, true, false},
        {MTLPixelFormatRGB10A2Unorm, kTarget, 64, false, false},
        {MTLPixelFormatRGB10A2Unorm, kTarget, 16, true, true},
        {MTLPixelFormatRGB10A2Unorm, kTarget, 8, true, false},
        {MTLPixelFormatDepth32Float, kTarget, 64, true, true},
        {MTLPixelFormatDepth32Float, kTarget | kView, 64, true, true},
        {MTLPixelFormatDepth32Float_Stencil8, kTarget | kView, 64, true, true},
        {MTLPixelFormatDepth16Unorm, kTarget, 64, false, false},
    };
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    const SEL ask = NSSelectorFromString(@"isCompressed");
    for (const Case& c : cases) {
        SCOPED_TRACE(testing::Message() << "format " << c.format << " usage " << c.usage
                                        << " side " << c.side << " optimized " << c.optimized);
        MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.format
                                                                                     width:c.side
                                                                                    height:c.side
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.usage = c.usage;
        d.allowGPUOptimizedContents = c.optimized;
        id<MTLTexture> t = [device newTextureWithDescriptor:d];
        ASSERT_NE(t, nil);
        EXPECT_EQ(texture_is_lossless((__bridge void*)t), c.lossless);
        if (![t respondsToSelector:ask]) continue;
        const auto answer =
            reinterpret_cast<BOOL (*)(id, SEL)>([static_cast<NSObject*>(t) methodForSelector:ask]);
        EXPECT_EQ(answer(t, ask) != NO, c.lossless) << "the driver's answer";
    }
    EXPECT_FALSE(texture_is_lossless(nullptr));
}

}  // namespace
