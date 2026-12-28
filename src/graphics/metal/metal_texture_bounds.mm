// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_texture_bounds.mm
/// @brief The texture bounds self-test (metal_texture_bounds.hpp).

#import <Metal/Metal.h>

#include "graphics/metal/metal_shader_validation.hpp"
#include "graphics/metal/metal_texture_bounds.hpp"
#include "graphics/shaders/translation_cache.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <vector>

namespace vitreo::graphics {

namespace {

/// Part of the kept answer's name: a changed test asks again.
constexpr u32 kTestVersion = 1;

/// One pipeline reaches every shape, element type and access the translated
/// shaders use. Views are reached through a table of handles, as a
/// descriptor heap's are.
constexpr char kKernel[] = R"(
#include <metal_stdlib>
using namespace metal;
struct Case { uint x, y, z, view, way, inside; };
template <typename T, access A> struct Flat { texture2d<T, A> t; };
template <typename T, access A> struct Layers { texture2d_array<T, A> t; };
template <typename T, access A> struct Volume { texture3d<T, A> t; };
constant constexpr access RW = access::read_write;
constant constexpr access W = access::write;
kernel void bounds(constant Case* cases [[buffer(0)]], device uint4* out [[buffer(1)]],
                   constant uint& load [[buffer(2)]],
                   constant Flat<float, RW>* f0 [[buffer(3)]], constant Layers<float, RW>* f1 [[buffer(4)]],
                   constant Volume<float, RW>* f2 [[buffer(5)]], constant Flat<uint, RW>* u0 [[buffer(6)]],
                   constant Layers<uint, RW>* u1 [[buffer(7)]], constant Volume<uint, RW>* u2 [[buffer(8)]],
                   constant Flat<int, RW>* s0 [[buffer(9)]], constant Layers<int, RW>* s1 [[buffer(10)]],
                   constant Volume<int, RW>* s2 [[buffer(11)]], constant Flat<float, W>* wf0 [[buffer(12)]],
                   constant Layers<float, W>* wf1 [[buffer(13)]], constant Volume<float, W>* wf2 [[buffer(14)]],
                   constant Flat<uint, W>* wu0 [[buffer(15)]], constant Layers<uint, W>* wu1 [[buffer(16)]],
                   constant Volume<uint, W>* wu2 [[buffer(17)]], constant Flat<int, W>* ws0 [[buffer(18)]],
                   constant Layers<int, W>* ws1 [[buffer(19)]], constant Volume<int, W>* ws2 [[buffer(20)]],
                   uint i [[thread_position_in_grid]]) {
    const Case c = cases[i];
    const uint2 at = uint2(c.x, c.y);
    const uint3 at3 = uint3(c.x, c.y, c.z);
    if (load != 0u) {
        uint4 v = uint4(0xDEADu);
        switch (c.way) {
        case 0u: v = as_type<uint4>(f0[c.view].t.read(at)); break;
        case 1u: v = as_type<uint4>(f1[c.view].t.read(at, c.z)); break;
        case 2u: v = as_type<uint4>(f2[c.view].t.read(at3)); break;
        case 3u: v = u0[c.view].t.read(at); break;
        case 4u: v = u1[c.view].t.read(at, c.z); break;
        case 5u: v = u2[c.view].t.read(at3); break;
        case 6u: v = as_type<uint4>(s0[c.view].t.read(at)); break;
        case 7u: v = as_type<uint4>(s1[c.view].t.read(at, c.z)); break;
        case 8u: v = as_type<uint4>(s2[c.view].t.read(at3)); break;
        default: break;
        }
        out[i] = v;
        return;
    }
    switch (c.way) {
    case 0u: f0[c.view].t.write(float4(1.0), at); break;
    case 1u: f1[c.view].t.write(float4(1.0), at, c.z); break;
    case 2u: f2[c.view].t.write(float4(1.0), at3); break;
    case 3u: u0[c.view].t.write(uint4(127u), at); break;
    case 4u: u1[c.view].t.write(uint4(127u), at, c.z); break;
    case 5u: u2[c.view].t.write(uint4(127u), at3); break;
    case 6u: s0[c.view].t.write(int4(127), at); break;
    case 7u: s1[c.view].t.write(int4(127), at, c.z); break;
    case 8u: s2[c.view].t.write(int4(127), at3); break;
    case 9u: wf0[c.view].t.write(float4(1.0), at); break;
    case 10u: wf1[c.view].t.write(float4(1.0), at, c.z); break;
    case 11u: wf2[c.view].t.write(float4(1.0), at3); break;
    case 12u: wu0[c.view].t.write(uint4(127u), at); break;
    case 13u: wu1[c.view].t.write(uint4(127u), at, c.z); break;
    case 14u: wu2[c.view].t.write(uint4(127u), at3); break;
    case 15u: ws0[c.view].t.write(int4(127), at); break;
    case 16u: ws1[c.view].t.write(int4(127), at, c.z); break;
    case 17u: ws2[c.view].t.write(int4(127), at3); break;
    default: break;
    }
}
)";
constexpr u32 kHandleTables = 18;  // buffers 3..20
constexpr u32 kWriteOnlyWays = 9;  // way = shape + 3 * element, plus this for access::write

struct Case {
    u32 x, y, z, view, way, inside;
};

enum Shape : u32 { kFlat = 0, kLayers = 1, kVolume = 2 };
enum Element : u32 { kFloat = 0, kUint = 1, kSint = 2 };

struct Format {
    MTLPixelFormat format;
    Element element;
    u32 bytes;
    bool alpha;
    bool loads;  // in Metal's read-write set (tier 2)
};

constexpr Format kFormats[] = {
    {MTLPixelFormatRGBA16Float, kFloat, 8, true, true},
    {MTLPixelFormatR32Uint, kUint, 4, false, true},
    {MTLPixelFormatR32Sint, kSint, 4, false, true},
    {MTLPixelFormatRGBA32Float, kFloat, 16, true, true},
    {MTLPixelFormatRGBA16Unorm, kFloat, 8, true, false},
    {MTLPixelFormatRGBA16Snorm, kFloat, 8, true, false},
    {MTLPixelFormatRGBA8Unorm, kFloat, 4, true, true},
    {MTLPixelFormatRGBA8Snorm, kFloat, 4, true, false},
    {MTLPixelFormatBGRA8Unorm, kFloat, 4, true, false},
    {MTLPixelFormatRGB10A2Unorm, kFloat, 4, true, false},
    {MTLPixelFormatRG11B10Float, kFloat, 4, false, false},
    {MTLPixelFormatRG32Float, kFloat, 8, false, false},
    {MTLPixelFormatRG16Float, kFloat, 4, false, false},
    {MTLPixelFormatRG16Unorm, kFloat, 4, false, false},
    {MTLPixelFormatRG16Snorm, kFloat, 4, false, false},
    {MTLPixelFormatRG8Unorm, kFloat, 2, false, false},
    {MTLPixelFormatRG8Snorm, kFloat, 2, false, false},
    {MTLPixelFormatR32Float, kFloat, 4, false, true},
    {MTLPixelFormatR16Float, kFloat, 2, false, true},
    {MTLPixelFormatR16Unorm, kFloat, 2, false, false},
    {MTLPixelFormatR16Snorm, kFloat, 2, false, false},
    {MTLPixelFormatR8Unorm, kFloat, 1, false, true},
    {MTLPixelFormatR8Snorm, kFloat, 1, false, false},
    {MTLPixelFormatRGBA32Uint, kUint, 16, true, true},
    {MTLPixelFormatRGBA16Uint, kUint, 8, true, true},
    {MTLPixelFormatRGBA8Uint, kUint, 4, true, true},
    {MTLPixelFormatRGB10A2Uint, kUint, 4, true, false},
    {MTLPixelFormatRG32Uint, kUint, 8, false, false},
    {MTLPixelFormatRG16Uint, kUint, 4, false, false},
    {MTLPixelFormatRG8Uint, kUint, 2, false, false},
    {MTLPixelFormatR16Uint, kUint, 2, false, true},
    {MTLPixelFormatR8Uint, kUint, 1, false, true},
    {MTLPixelFormatRGBA32Sint, kSint, 16, true, true},
    {MTLPixelFormatRGBA16Sint, kSint, 8, true, true},
    {MTLPixelFormatRGBA8Sint, kSint, 4, true, true},
    {MTLPixelFormatRG32Sint, kSint, 8, false, false},
    {MTLPixelFormatRG16Sint, kSint, 4, false, false},
    {MTLPixelFormatRG8Sint, kSint, 2, false, false},
    {MTLPixelFormatR16Sint, kSint, 2, false, true},
    {MTLPixelFormatR8Sint, kSint, 1, false, true},
};
constexpr usize kShapedFormats = 3;  // the first three also get every shape and view

/// Where one mip level and slice of a texture lies in the fill and
/// read-back buffers.
struct Region {
    u32 level, slice, width, height, depth, bytes;
    usize offset;
};

struct Texture {
    id<MTLTexture> texture;
    id<MTLBuffer> backing;  // a buffer-backed texture's memory
    std::vector<Region> regions;
    usize backing_offset{0};
};

/// A view and what it may reach: texel (x, y, z) of the view is texel
/// (x, y, z) of `level`, z counted from slice `slice` of an array.
struct View {
    id<MTLTexture> texture;  // nil: a null descriptor
    Format format;
    Shape shape;
    u32 width, height, depth;
    u32 owner, level, slice;
};

class BoundsTest {
public:
    explicit BoundsTest(id<MTLDevice> device) : m_device(device) {}
    TextureBoundsReport run();

private:
    id<MTLDevice> m_device;
    std::vector<Texture> m_textures;
    std::vector<View> m_views;
    std::vector<Case> m_cases;
    usize m_bytes{0};
    std::string m_error;

    bool fail(const char* what) {
        if (m_error.empty()) m_error = what;
        return false;
    }
    bool add_texture(const Format& format, Shape shape, u32 width, u32 height, u32 depth, u32 levels);
    bool add_linear(const Format& format, u32 width, u32 height);
    bool add_view(const Format& format, Shape shape, u32 owner, u32 level, u32 slice, u32 slices);
    bool build(bool tier2);
    void build_cases(bool tier2);
    void fill(std::vector<u8>& bytes) const;
};

/// A texel's fill: bytes from 0x31 to 0x70, which no stored value here has
/// throughout (1.0 and 127 hold a 0x00, 0x7F or 0xFF in every format).
constexpr u8 fill_byte(usize at) { return static_cast<u8>(0x31u + (at * 37u + at / 61u) % 64u); }

bool BoundsTest::add_texture(const Format& format, Shape shape, u32 width, u32 height, u32 depth,
                             u32 levels) {
    MTLTextureDescriptor* desc = [MTLTextureDescriptor new];
    desc.textureType = shape == kFlat     ? MTLTextureType2D
                       : shape == kLayers ? MTLTextureType2DArray
                                          : MTLTextureType3D;
    desc.pixelFormat = format.format;
    desc.width = width;
    desc.height = height;
    if (shape == kLayers) desc.arrayLength = depth;
    if (shape == kVolume) desc.depth = depth;
    desc.mipmapLevelCount = levels;
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    Texture made{[m_device newTextureWithDescriptor:desc], nil, {}};
    if (made.texture == nil) return fail("a texture could not be created");
    for (u32 level = 0; level < levels; ++level) {
        const u32 w = std::max(1u, width >> level), h = std::max(1u, height >> level);
        const u32 d = shape == kVolume ? std::max(1u, depth >> level) : 1u;
        for (u32 slice = 0; slice < (shape == kLayers ? depth : 1u); ++slice) {
            made.regions.push_back({level, slice, w, h, d, format.bytes, m_bytes});
            m_bytes += (usize{w} * h * d * format.bytes + 255u) & ~usize{255};
        }
    }
    m_textures.push_back(std::move(made));
    return true;
}

bool BoundsTest::add_linear(const Format& format, u32 width, u32 height) {
    // A texture over a buffer: rows end in padding, which must not change.
    const usize alignment =
        std::max<usize>([m_device minimumLinearTextureAlignmentForPixelFormat:format.format], 16);
    const usize pitch = (usize{width} * format.bytes + 2 * alignment - 1) / alignment * alignment;
    id<MTLBuffer> buffer = [m_device newBufferWithLength:pitch * (height + 2)
                                                 options:MTLResourceStorageModeShared];
    if (buffer == nil) return fail("a buffer could not be created");
    auto* bytes = static_cast<u8*>(buffer.contents);
    for (usize i = 0; i < buffer.length; ++i) bytes[i] = fill_byte(i);
    MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format.format
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    Texture made{[buffer newTextureWithDescriptor:desc offset:pitch bytesPerRow:pitch], buffer, {}};
    if (made.texture == nil) return fail("a buffer-backed texture could not be created");
    made.backing_offset = pitch;
    made.regions.push_back({0, 0, width, height, 1, format.bytes, pitch});
    m_textures.push_back(std::move(made));
    return true;
}

bool BoundsTest::add_view(const Format& format, Shape shape, u32 owner, u32 level, u32 slice, u32 slices) {
    id<MTLTexture> texture = m_textures[owner].texture;
    View view{texture, format, shape, 0, 0, 0, owner, level, slice};
    view.width = std::max(1u, static_cast<u32>(texture.width) >> level);
    view.height = std::max(1u, static_cast<u32>(texture.height) >> level);
    view.depth = shape == kVolume ? std::max(1u, static_cast<u32>(texture.depth) >> level) : slices;
    const MTLTextureType type = shape == kFlat     ? MTLTextureType2D
                                : shape == kLayers ? MTLTextureType2DArray
                                                   : MTLTextureType3D;
    if (texture.mipmapLevelCount != 1 || texture.arrayLength != slices || texture.textureType != type) {
        view.texture = [texture newTextureViewWithPixelFormat:format.format
                                                  textureType:type
                                                       levels:NSMakeRange(level, 1)
                                                       slices:NSMakeRange(slice, slices)];
        if (view.texture == nil) return fail("a view could not be created");
    }
    m_views.push_back(view);
    return true;
}

bool BoundsTest::build(bool tier2) {
    for (usize i = 0; i < std::size(kFormats); ++i) {
        const Format& format = kFormats[i];
        const auto next = [&] { return static_cast<u32>(m_textures.size()); };
        if (!add_texture(format, kFlat, 5, 3, 1, 1) || !add_view(format, kFlat, next() - 1, 0, 0, 1)) return false;
        if (i >= kShapedFormats) continue;
        if (!add_texture(format, kFlat, 12, 10, 1, 3) || !add_view(format, kFlat, next() - 1, 1, 0, 1)) return false;
        if (!add_texture(format, kLayers, 6, 5, 5, 2)) return false;
        const u32 layers = next() - 1;
        if (!add_view(format, kLayers, layers, 0, 0, 5) || !add_view(format, kLayers, layers, 0, 1, 2) ||
            !add_view(format, kLayers, layers, 1, 2, 2) || !add_view(format, kFlat, layers, 0, 2, 1)) {
            return false;
        }
        if (!add_texture(format, kVolume, 6, 5, 4, 2)) return false;
        const u32 volume = next() - 1;
        if (!add_view(format, kVolume, volume, 0, 0, 1) || !add_view(format, kVolume, volume, 1, 0, 1)) return false;
        if (!add_linear(format, 5, 3) || !add_view(format, kFlat, next() - 1, 0, 0, 1)) return false;
        for (Shape shape : {kFlat, kLayers, kVolume}) {
            // A null descriptor: every coordinate is outside, every
            // component missing or zero.
            m_views.push_back(View{nil, format, shape, 0, 0, 0, 0, 0, 0});
        }
    }
    build_cases(tier2);
    return true;
}

void BoundsTest::build_cases(bool tier2) {
    const auto outside = [](u32 n) {
        std::vector<u32> at;
        for (u32 v : {n, n + 1, 2 * n, 3 * n + 1, 64u, 255u, 256u, 1000u, 4096u, 16383u, 16384u, 32768u, 65535u,
                      65536u, 65537u, 131072u, 131073u, 1u << 20, (1u << 24) + 1u, 0x7FFFFFFFu, 0x80000000u,
                      0x80000001u, 0xFFFF0000u, 0xFFFF0001u, 0xFFFFFFFEu, 0xFFFFFFFFu}) {
            if (v >= n) at.push_back(v);
        }
        return at;
    };
    for (u32 index = 0; index < m_views.size(); ++index) {
        const View& view = m_views[index];
        const bool loads = view.format.loads && (tier2 || view.format.bytes == 4);
        const u32 way = view.shape + 3u * view.format.element;
        for (u32 pass = loads ? 0u : 1u; pass < 2u; ++pass) {
            const auto add = [&](u32 x, u32 y, u32 z, bool inside) {
                m_cases.push_back({x, y, view.shape == kFlat ? 0u : z, index,
                                   way + (pass == 0u ? 0u : kWriteOnlyWays), inside ? 1u : 0u});
            };
            const u32 mx = view.width / 2u, my = view.height / 2u, mz = view.depth / 2u;
            for (u32 v : outside(view.width)) add(v, my, mz, false);
            for (u32 v : outside(view.height)) add(mx, v, mz, false);
            if (view.shape != kFlat) {
                for (u32 v : outside(view.depth)) add(mx, my, v, false);
            }
            for (u32 v : {0u, 65536u, 0x80000000u, 0xFFFFFFFFu}) {
                add(view.width + v, view.height + v, view.depth + v, false);
            }
            if (view.texture == nil) {
                add(0, 0, 0, false);
                continue;
            }
            // One texel inside: the view is the one meant, and stores arrive.
            add(pass == 0u ? view.width - 1u : 0u, view.height - 1u, view.depth - 1u, true);
        }
    }
    // The last group adds v to a size: drop what wrapped back inside.
    std::erase_if(m_cases, [&](const Case& c) {
        const View& view = m_views[c.view];
        return c.inside == 0u && c.x < view.width && c.y < view.height &&
               (view.shape == kFlat || c.z < view.depth);
    });
}

void BoundsTest::fill(std::vector<u8>& bytes) const {
    bytes.resize(m_bytes);
    for (usize i = 0; i < bytes.size(); ++i) bytes[i] = fill_byte(i);
}

TextureBoundsReport BoundsTest::run() {
    TextureBoundsReport report;
    const auto stop = [&](const std::string& why) {
        report.detail = why;
        return report;
    };
    if (m_device.argumentBuffersSupport != MTLArgumentBuffersTier2) return stop("no argument buffers of tier 2");
    NSError* error = nil;
    MTLCompileOptions* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> library = [m_device newLibraryWithSource:@(kKernel) options:options error:&error];
    id<MTLFunction> function = [library newFunctionWithName:@"bounds"];
    if (function == nil) {
        const char* why = error.localizedDescription.UTF8String;
        return stop(std::string("the kernel does not compile: ") + (why != nullptr ? why : ""));
    }
    id<MTLComputePipelineState> pipeline = [m_device newComputePipelineStateWithFunction:function error:&error];
    id<MTLCommandQueue> queue = [m_device newCommandQueue];
    if (pipeline == nil || queue == nil) return stop("no pipeline or queue");
    if (!build([m_device readWriteTextureSupport] == MTLReadWriteTextureTier2)) return stop(m_error);

    std::vector<u8> filled;
    fill(filled);
    constexpr MTLResourceOptions shared = MTLResourceStorageModeShared;
    id<MTLBuffer> source = [m_device newBufferWithBytes:filled.data() length:filled.size() options:shared];
    id<MTLBuffer> result = [m_device newBufferWithLength:filled.size() options:shared];
    id<MTLBuffer> cases = [m_device newBufferWithBytes:m_cases.data()
                                                length:m_cases.size() * sizeof(Case)
                                               options:shared];
    id<MTLBuffer> loaded = [m_device newBufferWithLength:m_cases.size() * 16 options:shared];
    id<MTLBuffer> handles = [m_device newBufferWithLength:m_views.size() * sizeof(MTLResourceID) options:shared];
    if (source == nil || result == nil || cases == nil || loaded == nil || handles == nil) return stop("no memory");
    auto* handle = static_cast<MTLResourceID*>(handles.contents);
    for (usize i = 0; i < m_views.size(); ++i) {
        handle[i] = m_views[i].texture != nil ? m_views[i].texture.gpuResourceID : MTLResourceID{};
    }

    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> upload = [commands blitCommandEncoder];
    for (const Texture& t : m_textures) {
        if (t.backing != nil) continue;
        for (const Region& r : t.regions) {
            [upload copyFromBuffer:source
                       sourceOffset:r.offset
                  sourceBytesPerRow:r.width * r.bytes
                sourceBytesPerImage:usize{r.width} * r.height * r.bytes
                         sourceSize:MTLSizeMake(r.width, r.height, r.depth)
                          toTexture:t.texture
                   destinationSlice:r.slice
                   destinationLevel:r.level
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
    [upload endEncoding];
    for (u32 load = 0; load < 2; ++load) {
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:cases offset:0 atIndex:0];
        [encoder setBuffer:loaded offset:0 atIndex:1];
        [encoder setBytes:&load length:sizeof load atIndex:2];
        for (u32 k = 0; k < kHandleTables; ++k) [encoder setBuffer:handles offset:0 atIndex:3 + k];
        for (const Texture& t : m_textures) {
            [encoder useResource:t.texture usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        }
        [encoder dispatchThreads:MTLSizeMake(m_cases.size(), 1, 1)
            threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64, pipeline.maxTotalThreadsPerThreadgroup), 1, 1)];
        [encoder endEncoding];
    }
    id<MTLBlitCommandEncoder> download = [commands blitCommandEncoder];
    for (const Texture& t : m_textures) {
        if (t.backing != nil) continue;
        for (const Region& r : t.regions) {
            [download copyFromTexture:t.texture
                          sourceSlice:r.slice
                          sourceLevel:r.level
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(r.width, r.height, r.depth)
                             toBuffer:result
                    destinationOffset:r.offset
               destinationBytesPerRow:r.width * r.bytes
             destinationBytesPerImage:usize{r.width} * r.height * r.bytes];
        }
    }
    [download endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return stop("the GPU did not complete the test");
    report.ran = true;
    report.cases = static_cast<u32>(m_cases.size());

    // Loads, and the texels the stores inside a view may have changed.
    std::map<std::pair<id<MTLBuffer>, usize>, u32> stored;  // first byte of a texel -> its bytes
    const auto* got = static_cast<const u32*>(loaded.contents);
    for (usize i = 0; i < m_cases.size(); ++i) {
        const Case& c = m_cases[i];
        const View& view = m_views[c.view];
        const auto describe = [&](const char* what) {
            char text[256];
            std::snprintf(text, sizeof text,
                          "%s: format %lu shape %u view %u way %u at (%u, %u, %u) of %u x %u x %u: %08x %08x %08x %08x",
                          what, static_cast<unsigned long>(view.format.format), view.shape, c.view, c.way, c.x, c.y,
                          c.z, view.width, view.height, view.depth, got[i * 4], got[i * 4 + 1], got[i * 4 + 2],
                          got[i * 4 + 3]);
            return std::string(text);
        };
        if (c.inside != 0u) {
            const Texture& t = m_textures[view.owner];
            const bool volume = view.shape == kVolume;
            const u32 slice = volume ? 0u : view.slice + (view.shape == kLayers ? c.z : 0u);
            const auto region = std::find_if(t.regions.begin(), t.regions.end(), [&](const Region& r) {
                return r.level == view.level && r.slice == slice;
            });
            const usize pitch = t.backing != nil ? t.backing_offset : usize{region->width} * region->bytes;
            const usize at = region->offset + (volume ? c.z : 0u) * pitch * region->height + c.y * pitch +
                             c.x * region->bytes;
            stored[{t.backing != nil ? t.backing : result, at}] = region->bytes;
        }
        if (c.way >= kWriteOnlyWays) continue;
        const bool zero = got[i * 4] == 0u;
        if (c.inside != 0u) {
            // The store above put 1.0 or 127 there.
            if (zero) return stop(describe("a load inside the view missed the store"));
            continue;
        }
        const u32 one = view.format.element == kFloat ? 0x3F800000u : 1u;
        // Through a null descriptor the format is unknown to the GPU.
        const u32 alpha = view.texture != nil && !view.format.alpha ? one : 0u;
        const bool null_alpha = view.texture == nil && (got[i * 4 + 3] == 0u || got[i * 4 + 3] == one);
        if (!zero || got[i * 4 + 1] != 0u || got[i * 4 + 2] != 0u ||
            (got[i * 4 + 3] != alpha && !null_alpha)) {
            return stop(describe("a load outside the view"));
        }
    }
    // Stores: every byte is as filled, but for the texels stored inside.
    const auto compare = [&](id<MTLBuffer> buffer, const u8* bytes, usize begin, usize end) {
        for (usize at = begin; at < end;) {
            const auto texel = stored.find({buffer, at});
            if (texel == stored.end()) {
                if (bytes[at] != fill_byte(at)) return false;
                ++at;
                continue;
            }
            bool changed = false;
            for (u32 k = 0; k < texel->second; ++k) changed |= bytes[at + k] != fill_byte(at + k);
            if (!changed) return false;
            at += texel->second;
        }
        return true;
    };
    for (const Texture& t : m_textures) {
        const char* failure = "a store outside a view changed a texture, or one inside did not arrive";
        if (t.backing != nil) {
            if (!compare(t.backing, static_cast<const u8*>(t.backing.contents), 0, t.backing.length)) return stop(failure);
            continue;
        }
        for (const Region& r : t.regions) {
            const usize end = r.offset + usize{r.width} * r.height * r.depth * r.bytes;
            if (!compare(result, static_cast<const u8*>(result.contents), r.offset, end)) return stop(failure);
        }
    }
    report.matches = true;
    return report;
}

bool read_answer(const std::string& path, bool& matches) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) return false;
    char text[4] = {};
    const usize n = std::fread(text, 1, sizeof text, file);
    std::fclose(file);
    if (n != 2 || text[1] != '\n' || (text[0] != '0' && text[0] != '1')) return false;
    matches = text[0] == '1';
    return true;
}

void keep_answer(const std::string& path, bool matches) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec) return;
    const std::string temporary = path + "." + std::to_string(::getpid());
    std::FILE* file = std::fopen(temporary.c_str(), "wb");
    if (file == nullptr) return;
    const bool written = std::fwrite(matches ? "1\n" : "0\n", 1, 2, file) == 2;
    if (std::fclose(file) != 0 || !written || std::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
    }
}

}  // namespace

TextureBoundsReport test_texture_bounds(void* device) {
    if (device == nullptr) return {};
    @autoreleasepool {
        return BoundsTest((__bridge id<MTLDevice>)device).run();
    }
}

std::string texture_bounds_answer_path(void* device, const std::string& directory) {
    if (device == nullptr || directory.empty()) return {};
    @autoreleasepool {
        id<MTLDevice> gpu = (__bridge id<MTLDevice>)device;
        const char* gpu_name = gpu.name.UTF8String;
        std::string name = "texture-bounds-" + std::to_string(kTestVersion) + "-" +
                           TranslationCache::system_build() + "-" + (gpu_name != nullptr ? gpu_name : "");
        for (char& c : name) {
            if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '-') c = '_';
        }
        return directory + "/" + name;
    }
}

bool ask_texture_bounds(void* device, const std::string& directory) {
    const std::string path = texture_bounds_answer_path(device, directory);
    bool matches = false;
    if (!path.empty() && read_answer(path, matches)) return matches;
    const TextureBoundsReport report = test_texture_bounds(device);
    matches = report.ran && report.matches;
    if (report.ran && !path.empty()) keep_answer(path, matches);
    if (!matches) {
        std::fprintf(stderr, "[metal] texture bounds stay checked in shaders: %s\n", report.detail.c_str());
    }
    return matches;
}

namespace {

std::mutex g_answers_mutex;
std::map<void*, bool> g_answers;
std::optional<bool> g_answer_for_test;

bool shader_validation_active() {
    const char* global = std::getenv("MTL_SHADER_VALIDATION");
    return metal_shader_validation_requested() || (global != nullptr && global[0] == '1');
}

}  // namespace

bool texture_bounds_match_d3d(void* device) {
    std::lock_guard lock(g_answers_mutex);
    if (g_answer_for_test) return *g_answer_for_test;
    if (device == nullptr) return false;
    if (const auto known = g_answers.find(device); known != g_answers.end()) return known->second;
    const bool matches = !shader_validation_active() &&
                         ask_texture_bounds(device, persistent_cache_directory("gpu-facts"));
    g_answers[device] = matches;
    return matches;
}

void set_texture_bounds_match_for_test(std::optional<bool> matches) {
    std::lock_guard lock(g_answers_mutex);
    g_answer_for_test = matches;
}

}  // namespace vitreo::graphics
