// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_uav_compression.mm
/// @brief VITREO_METAL_UAV_COMPRESSION (lever L2): a UAV texture is created
///        without MTLTextureUsagePixelFormatView when the typed fill covers
///        its format, so it keeps lossless compression; its UAV clears still
///        store the texel bits verbatim (typed view, or blit for bits a typed
///        store cannot promise); a texture made for format views still reads
///        every castable member through its view.

#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_backend_texture_3d.hpp"
#include "graphics/metal/metal_backend_texture_ops.hpp"
#include "graphics/metal/metal_device.hpp"

#include <array>
#include <cstring>
#include <random>
#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

struct Covered {
    PixelFormat format;
    unsigned bytes;
};

// Every PixelFormat the typed fill covers (typed_fill_format).
const Covered kCovered[] = {
    {PixelFormat::R8Unorm, 1},      {PixelFormat::RG8Unorm, 2},
    {PixelFormat::RGBA8Unorm, 4},   {PixelFormat::BGRA8Unorm, 4},
    {PixelFormat::R16Unorm, 2},     {PixelFormat::RG16Unorm, 4},
    {PixelFormat::RGBA16Unorm, 8},  {PixelFormat::R8Snorm, 1},
    {PixelFormat::RG8Snorm, 2},     {PixelFormat::RGBA8Snorm, 4},
    {PixelFormat::R16Snorm, 2},     {PixelFormat::RG16Snorm, 4},
    {PixelFormat::RGBA16Snorm, 8},  {PixelFormat::R16Float, 2},
    {PixelFormat::RG16Float, 4},    {PixelFormat::RGBA16Float, 8},
    {PixelFormat::R32Float, 4},     {PixelFormat::RG32Float, 8},
    {PixelFormat::RGBA32Float, 16}, {PixelFormat::R8Uint, 1},
    {PixelFormat::RG8Uint, 2},      {PixelFormat::RGBA8Uint, 4},
    {PixelFormat::R16Uint, 2},      {PixelFormat::RG16Uint, 4},
    {PixelFormat::RGBA16Uint, 8},   {PixelFormat::R32Uint, 4},
    {PixelFormat::RG32Uint, 8},     {PixelFormat::RGBA32Uint, 16},
    {PixelFormat::R8Sint, 1},       {PixelFormat::RG8Sint, 2},
    {PixelFormat::RGBA8Sint, 4},    {PixelFormat::R16Sint, 2},
    {PixelFormat::RG16Sint, 4},     {PixelFormat::RGBA16Sint, 8},
    {PixelFormat::R32Sint, 4},      {PixelFormat::RG32Sint, 8},
    {PixelFormat::RGBA32Sint, 16},  {PixelFormat::RGB10A2Unorm, 4},
    {PixelFormat::RGB10A2Uint, 4},  {PixelFormat::RG11B10Float, 4},
};

std::unique_ptr<BackendTexture2D> uav_texture(PixelFormat format,
                                              unsigned width, unsigned height,
                                              bool format_views = false,
                                              bool rt = false) {
    BackendTexture2DDesc td{};
    td.width = width;
    td.height = height;
    td.mip_levels = 1;
    td.array_size = 1;
    td.pixel_format = format;
    td.shader_resource = true;
    td.unordered_access = true;
    td.render_target = rt;
    td.pixel_format_view = format_views;
    return MetalDevice::instance().create_texture_2d(td, nullptr, 0);
}

id<MTLTexture> mtl(BackendTexture2D& t) {
    return (__bridge id<MTLTexture>)static_cast<MetalBackendTexture2D&>(t)
        .native_handle();
}

/// Texel patterns: zero, all ones, ordinary values, and random bits (NaNs,
/// denormals and SNORM minima among them, which take the blit).
std::vector<std::vector<u8>> patterns(unsigned bytes) {
    std::vector<std::vector<u8>> out;
    out.emplace_back(bytes, 0x00);
    out.emplace_back(bytes, 0xFF);
    out.emplace_back(bytes, 0x80);
    std::vector<u8> plain(bytes);
    for (unsigned i = 0; i < bytes; ++i) {
        plain[i] = static_cast<u8>(0x12 + 0x22 * i) & 0x7F;
    }
    out.push_back(plain);
    std::mt19937 rng(1234 + bytes);
    for (int n = 0; n < 24; ++n) {
        std::vector<u8> r(bytes);
        for (auto& b : r) b = static_cast<u8>(rng());
        out.push_back(r);
    }
    return out;
}

}  // namespace

TEST(UavCompression, CoveredUavFormatsAreCreatedWithoutPixelFormatView) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    for (const Covered& c : kCovered) {
        auto t = uav_texture(c.format, 16, 16);
        ASSERT_TRUE(t) << static_cast<unsigned>(c.format);
        // R32Float keeps the flag: its atomics use an R32Uint view.
        EXPECT_EQ((mtl(*t).usage & MTLTextureUsagePixelFormatView) != 0,
                  c.format == PixelFormat::R32Float)
            << "format " << static_cast<unsigned>(c.format);
        EXPECT_NE(mtl(*t).usage & MTLTextureUsageShaderWrite, 0u);
        // A resource made for format views (typeless / castable) keeps it.
        auto v = uav_texture(c.format, 16, 16, true);
        ASSERT_TRUE(v);
        EXPECT_NE(mtl(*v).usage & MTLTextureUsagePixelFormatView, 0u)
            << "format " << static_cast<unsigned>(c.format);
    }
    // sRGB is not covered: no typed UAV, but a texture asked for keeps the
    // flag; an uncovered UAV format (packed 16-bit) keeps it for its clear.
    auto packed = uav_texture(PixelFormat::B5G6R5Unorm, 16, 16);
    if (packed) {
        EXPECT_NE(mtl(*packed).usage & MTLTextureUsagePixelFormatView, 0u);
    }
}

TEST(UavCompression, UavClearStoresTheTexelBitsVerbatimInEveryCoveredFormat) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    for (const bool rt : {false, true}) {
        for (const Covered& c : kCovered) {
            for (const auto& texel : patterns(c.bytes)) {
                auto t = uav_texture(c.format, 4, 2, false, rt);
                ASSERT_TRUE(t);
                // Fill (1,0)-(3,2): leave column 0 at its initial zero.
                const std::vector<u8> zero(c.bytes * 4 * 2, 0);
                ASSERT_TRUE(t->fill_texels(zero.data(), c.bytes, 0, 0, 1, 0,
                                           0, 4, 2));
                ASSERT_TRUE(t->fill_texels(texel.data(), c.bytes, 0, 0, 1, 1,
                                           0, 3, 2))
                    << "format " << static_cast<unsigned>(c.format);
                std::vector<u8> out(c.bytes * 4 * 2, 0xEE);
                ASSERT_TRUE(t->readback_slice(0, 0, out.data(), c.bytes * 4));
                for (unsigned y = 0; y < 2; ++y) {
                    for (unsigned x = 0; x < 4; ++x) {
                        const u8* got = out.data() + (y * 4 + x) * c.bytes;
                        if (x == 0) {
                            EXPECT_EQ(std::memcmp(got, zero.data(), c.bytes), 0)
                                << "format " << static_cast<unsigned>(c.format)
                                << " outside the box";
                            continue;
                        }
                        ASSERT_EQ(std::memcmp(got, texel.data(), c.bytes), 0)
                            << "format " << static_cast<unsigned>(c.format)
                            << " rt " << rt << " texel " << x << "," << y
                            << " first byte " << unsigned(texel[0]) << " got "
                            << unsigned(got[0]);
                    }
                }
            }
        }
    }
}

TEST(UavCompression, VolumeUavClearStoresTheTexelBitsWithoutPixelFormatView) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    for (const PixelFormat format :
         {PixelFormat::RGBA16Float, PixelFormat::RGBA8Unorm,
          PixelFormat::RG11B10Float, PixelFormat::RG16Sint}) {
        BackendTexture3DDesc vd{};
        vd.width = 2;
        vd.height = 1;
        vd.depth = 4;
        vd.mip_levels = 2;
        vd.pixel_format = format;
        vd.shader_resource = true;
        vd.unordered_access = true;
        auto volume = device.create_texture_3d(vd, nullptr, 0, 0);
        ASSERT_TRUE(volume);
        const unsigned bytes = format == PixelFormat::RGBA16Float ? 8u : 4u;
        id<MTLTexture> tex = (__bridge id<MTLTexture>)static_cast<
            MetalBackendTexture3D*>(volume.get())->native_handle();
        EXPECT_EQ(tex.usage & MTLTextureUsagePixelFormatView, 0u);
        for (const auto& texel : patterns(bytes)) {
            ASSERT_TRUE(volume->fill_texels(texel.data(), bytes, 0, 0, 0, 1,
                                            2, 1, 2));
            for (unsigned w = 1; w < 3; ++w) {
                std::array<u8, 16> row{};
                ASSERT_TRUE(volume->readback_w_slice(0, w, row.data(),
                                                     bytes * 2));
                EXPECT_EQ(std::memcmp(row.data(), texel.data(), bytes), 0);
                EXPECT_EQ(std::memcmp(row.data() + bytes, texel.data(), bytes),
                          0);
            }
        }
    }
}

namespace {

struct ReadKernels {
    id<MTLComputePipelineState> f, u, i;
};

ReadKernels& read_kernels(id<MTLDevice> device) {
    static ReadKernels k = [&] {
        NSError* error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void rf(texture2d<float> t [[texture(0)]], device float4* o [[buffer(0)]]) { o[0] = t.read(uint2(0,0)); }\n"
            "kernel void ru(texture2d<uint> t [[texture(0)]], device uint4* o [[buffer(0)]]) { o[0] = t.read(uint2(0,0)); }\n"
            "kernel void ri(texture2d<int> t [[texture(0)]], device int4* o [[buffer(0)]]) { o[0] = t.read(uint2(0,0)); }\n"
            options:nil error:&error];
        ReadKernels r{};
        if (lib == nil) return r;
        r.f = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rf"] error:&error];
        r.u = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"ru"] error:&error];
        r.i = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"ri"] error:&error];
        return r;
    }();
    return k;
}

/// The texel (0,0) of `view` read in a shader, as 4 words.
std::array<u32, 4> shader_read(id<MTLTexture> view, TypedFillKind kind) {
    id<MTLDevice> device = view.device;
    ReadKernels& k = read_kernels(device);
    id<MTLBuffer> out = [device newBufferWithLength:16
                                            options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:kind == TypedFillKind::Float ? k.f
                                 : kind == TypedFillKind::Uint ? k.u : k.i];
    [enc setTexture:view atIndex:0];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    std::array<u32, 4> words{};
    std::memcpy(words.data(), out.contents, 16);
    return words;
}

}  // namespace

// D3D typeless families and castable members (Learn, "Format Conversion
// using Direct3D 10.1"; D3D12 CastableFormats): a texture made for format
// views (pixel_format_view) is filled through its unsigned view and read
// through each member's view; each read is the member's decode of the bits.
TEST(UavCompression, CastableViewsOfAFormatViewTextureReadEveryMember) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    const std::vector<std::vector<PixelFormat>> families = {
        {PixelFormat::RGBA8Unorm, PixelFormat::RGBA8Uint,
         PixelFormat::RGBA8Snorm, PixelFormat::RGBA8Sint},
        {PixelFormat::RGBA16Float, PixelFormat::RGBA16Unorm,
         PixelFormat::RGBA16Uint, PixelFormat::RGBA16Snorm,
         PixelFormat::RGBA16Sint},
        {PixelFormat::RG16Float, PixelFormat::RG16Unorm, PixelFormat::RG16Uint,
         PixelFormat::RG16Snorm, PixelFormat::RG16Sint},
        {PixelFormat::R32Float, PixelFormat::R32Uint, PixelFormat::R32Sint},
        {PixelFormat::RG32Float, PixelFormat::RG32Uint, PixelFormat::RG32Sint},
        {PixelFormat::RGBA32Float, PixelFormat::RGBA32Uint,
         PixelFormat::RGBA32Sint},
        {PixelFormat::R16Float, PixelFormat::R16Unorm, PixelFormat::R16Uint,
         PixelFormat::R16Snorm, PixelFormat::R16Sint},
        {PixelFormat::R8Unorm, PixelFormat::R8Uint, PixelFormat::R8Snorm,
         PixelFormat::R8Sint},
        {PixelFormat::RG8Unorm, PixelFormat::RG8Uint, PixelFormat::RG8Snorm,
         PixelFormat::RG8Sint},
        {PixelFormat::RGB10A2Unorm, PixelFormat::RGB10A2Uint},
    };
    const std::array<u8, 16> bits{0x12, 0x34, 0x56, 0x78, 0x1A, 0x3C,
                                  0x5E, 0x70, 0x13, 0x35, 0x57, 0x79,
                                  0x1B, 0x3D, 0x5F, 0x71};
    for (const auto& family : families) {
        for (const PixelFormat stored : family) {
            auto t = uav_texture(stored, 4, 4, true);
            ASSERT_TRUE(t);
            const unsigned bytes = format_table(stored).bytes_per_pixel;
            ASSERT_TRUE(t->fill_texels(bits.data(), bytes, 0, 0, 1, 0, 0, 4, 4));
            std::vector<u8> sync(bytes * 16);
            ASSERT_TRUE(t->readback_slice(0, 0, sync.data(), bytes * 4));
            ASSERT_EQ(std::memcmp(sync.data(), bits.data(), bytes), 0);
            for (const PixelFormat member : family) {
                BackendTextureViewDesc view{};
                view.pixel_format = member;
                view.dimension = BackendTextureViewDimension::Texture2D;
                view.mip_levels = 1;
                view.array_size = 1;
                void* handle = static_cast<MetalBackendTexture2D&>(*t)
                                   .native_shader_handle(view, true);
                ASSERT_NE(handle, nullptr)
                    << unsigned(stored) << " as " << unsigned(member);
                const TypedFillFormat f = typed_fill_format(
                    format_table(member).mtl_pixel_format);
                TypedFillValue expected{};
                ASSERT_TRUE(typed_fill_value(f, bits.data(), bytes, expected));
                const auto got = shader_read((__bridge id<MTLTexture>)handle,
                                             expected.kind);
                for (unsigned c = 0; c < f.channels; ++c) {
                    if (expected.kind == TypedFillKind::Float) {
                        float a, b;
                        std::memcpy(&a, &got[c], 4);
                        std::memcpy(&b, &expected.value[c], 4);
                        EXPECT_NEAR(a, b, std::abs(b) * 1e-6f)
                            << unsigned(stored) << " as " << unsigned(member)
                            << " c" << c;
                    } else {
                        EXPECT_EQ(got[c], expected.value[c])
                            << unsigned(stored) << " as " << unsigned(member)
                            << " c" << c;
                    }
                }
            }
        }
    }
}

// A compressible UAV still makes every view D3D allows of a fully typed
// resource: its own format at any type/mip/slice window, and the sRGB twin;
// a reinterpreting view fails (null) instead of aborting in Metal.
TEST(UavCompression, CompressibleUavMakesSameFormatAndSrgbTwinViews) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendTexture2DDesc td{};
    td.width = 8;
    td.height = 8;
    td.mip_levels = 3;
    td.array_size = 2;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.shader_resource = true;
    td.unordered_access = true;
    auto t = device.create_texture_2d(td, nullptr, 0);
    ASSERT_TRUE(t);
    auto& m = static_cast<MetalBackendTexture2D&>(*t);
    EXPECT_EQ(mtl(*t).usage & MTLTextureUsagePixelFormatView, 0u);
    BackendTextureViewDesc v{};
    v.pixel_format = PixelFormat::RGBA8Unorm;
    v.dimension = BackendTextureViewDimension::Texture2D;
    v.most_detailed_mip = 1;
    v.mip_levels = 1;
    v.first_array_slice = 1;
    v.array_size = 1;
    EXPECT_NE(m.native_shader_handle(v, true), nullptr);
    v.pixel_format = PixelFormat::RGBA8Unorm_sRGB;
    EXPECT_NE(m.native_shader_handle(v, true), nullptr);
    v.pixel_format = PixelFormat::RGBA8Uint;
    EXPECT_EQ(m.native_shader_handle(v, true), nullptr);
    // Its typed clear goes through the own-format view: exact bits.
    const std::array<u8, 4> texel{0x01, 0x80, 0xFE, 0x7F};
    ASSERT_TRUE(t->fill_texels(texel.data(), 4, 1, 1, 1, 0, 0, 4, 4));
    std::array<u8, 16 * 4> level{};  // 4x4 texels of mip 1
    ASSERT_TRUE(t->readback_slice(1, 1, level.data(), 16));
    for (unsigned i = 0; i < 16; ++i) {
        EXPECT_EQ(std::memcmp(level.data() + 4 * i, texel.data(), 4), 0) << i;
    }
}
