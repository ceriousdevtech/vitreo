// SPDX-License-Identifier: LGPL-2.1-only
/// @file metal_frame_interpolator.mm
/// @brief Resources and encoding of MetalFrameInterpolator.

#import <Metal/Metal.h>

#include "graphics/metal/metal_frame_interpolator.hpp"
#include "graphics/metal/metal_frame_interpolator_msl.hpp"
#include "graphics/metal/metal_internal_pipeline.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <utility>

namespace vitreo::graphics {

namespace {

constexpr u32 kLevels = 5;
/// Bytes between two slots' counters.
constexpr usize kCounterStride = 256;

// The programs' own layouts (metal_frame_interpolator_msl.hpp).
struct Shape {
    u32 size[2];
    u32 cells[2];
};
struct Level {
    float scale;
    float penalty;
};
struct Counters {
    u32 busy;
    MTLDispatchThreadgroupsIndirectArguments tiles;
    MTLDrawPrimitivesIndirectArguments screen;
    MTLDrawPrimitivesIndirectArguments quads;
    u32 changed;
    u32 unmatched;
};

using Pipeline = id<MTLComputePipelineState>;
using Encoder = id<MTLComputeCommandEncoder>;

id<MTLTexture> make_texture(id<MTLDevice> device, MTLPixelFormat format, u32 width, u32 height,
                            MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite) {
    MTLTextureDescriptor* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.usage = usage;
    desc.storageMode = MTLStorageModePrivate;
    return [device newTextureWithDescriptor:desc];
}

void run(Encoder encoder, Pipeline pipeline, NSUInteger width, NSUInteger height) {
    [encoder setComputePipelineState:pipeline];
    [encoder dispatchThreads:MTLSizeMake(width, height, 1)
        threadsPerThreadgroup:height > 1 ? MTLSizeMake(8, 8, 1) : MTLSizeMake(std::min<NSUInteger>(width, 64), 1, 1)];
}

/// What was written so far is there for what comes next.
void step(Encoder encoder) {
    [encoder memoryBarrierWithScope:MTLBarrierScopeTextures | MTLBarrierScopeBuffers];
}

/// The compiled GPU programs for one device and pixel format.
struct Programs {
    Pipeline luma = nil, smaller = nil, search_first = nil, search = nil, search_last = nil;
    Pipeline median = nil, check = nil, clear = nil, project = nil, sort = nil, arguments = nil;
    Pipeline tiles = nil;
    id<MTLRenderPipelineState> covered = nil, plain = nil, busy = nil;

    [[nodiscard]] bool compile(id<MTLDevice> device, MTLPixelFormat format);
};

/// Compiled once and kept: a program makes a new swap chain at every size its
/// window passes through. Null when they do not compile, then and later.
std::shared_ptr<const Programs> programs_for(id<MTLDevice> device, MTLPixelFormat format) {
    static std::mutex mu;  // a second one waits for the first instead of compiling again
    static std::map<std::pair<u64, MTLPixelFormat>, std::shared_ptr<const Programs>> compiled;
    std::lock_guard<std::mutex> lock(mu);
    const auto [entry, fresh] = compiled.try_emplace({device.registryID, format});
    if (fresh) {
        auto programs = std::make_shared<Programs>();
        if (programs->compile(device, format)) entry->second = std::move(programs);
    }
    return entry->second;
}

}  // namespace

struct MetalFrameInterpolator::State {
    id<MTLDevice> device = nil;
    std::shared_ptr<const Programs> programs;

    Shape shape{};
    u32 level_width[kLevels]{}, level_height[kLevels]{};
    /// Luminance of the two frames; [newest] is that of the later one.
    id<MTLTexture> luminance[2][kLevels]{};
    u32 newest = 0;
    /// Vectors of the earlier frame's cells and of the later one's.
    id<MTLTexture> field[2][kLevels]{}, calmed[2]{}, checked[2]{};
    id<MTLTexture> choice = nil, fixed = nil;
    id<MTLBuffer> middle[2]{}, busy_blocks = nil, counters = nil;

    void encode_luminance(Encoder encoder, id<MTLTexture> frame, u32 which, NSUInteger counters_at);
};

bool Programs::compile(id<MTLDevice> device, MTLPixelFormat format) {
    NSError* error = nil;
    MTLCompileOptions* options = [MTLCompileOptions new];
    options.languageVersion = MTLLanguageVersion3_0;
    id<MTLLibrary> library = [device newLibraryWithSource:@(kFrameInterpolatorMsl) options:options error:&error];
    if (library == nil) {
        std::fprintf(stderr, "[frame-generation] the GPU programs do not compile: %s\n",
                     error != nil ? error.localizedDescription.UTF8String : "unknown error");
        return false;
    }
    bool all = true;
    const auto build = [&](NSString* name, int first = -1, int last = -1) -> Pipeline {
        NSError* why = nil;
        id<MTLFunction> function = nil;
        if (first < 0) {
            function = [library newFunctionWithName:name];
        } else {
            MTLFunctionConstantValues* values = [MTLFunctionConstantValues new];
            const bool constants[2] = {first != 0, last != 0};
            [values setConstantValues:constants type:MTLDataTypeBool withRange:NSMakeRange(0, 2)];
            function = [library newFunctionWithName:name constantValues:values error:&why];
        }
        Pipeline pipeline = new_internal_compute_pipeline(device, function, &why);
        if (pipeline == nil || pipeline.maxTotalThreadsPerThreadgroup < 64) {
            std::fprintf(stderr, "[frame-generation] no pipeline for %s: %s\n", name.UTF8String,
                         why != nil ? why.localizedDescription.UTF8String : "threadgroups of 64 do not fit");
            all = false;
        }
        return pipeline;
    };
    luma = build(@"fi_luma");
    smaller = build(@"fi_smaller");
    search_first = build(@"fi_search", 1, 0);
    search = build(@"fi_search", 0, 0);
    search_last = build(@"fi_search", 0, 1);
    median = build(@"fi_median");
    check = build(@"fi_check");
    clear = build(@"fi_clear");
    project = build(@"fi_project");
    sort = build(@"fi_sort");
    arguments = build(@"fi_arguments");
    tiles = build(@"fi_tiles");
    const auto draw = [&](NSString* vertex, NSString* fragment, MTLPixelFormat format) {
        MTLRenderPipelineDescriptor* desc = [MTLRenderPipelineDescriptor new];
        desc.label = [@"vitreo:" stringByAppendingString:fragment];
        desc.vertexFunction = [library newFunctionWithName:vertex];
        desc.fragmentFunction = [library newFunctionWithName:fragment];
        desc.colorAttachments[0].pixelFormat = format;
        NSError* why = nil;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&why];
        if (pipeline == nil) {
            std::fprintf(stderr, "[frame-generation] no pipeline for %s: %s\n", fragment.UTF8String,
                         why != nil ? why.localizedDescription.UTF8String : "unknown error");
            all = false;
        }
        return pipeline;
    };
    covered = draw(@"fi_block", @"fi_fixed", MTLPixelFormatR8Unorm);
    plain = draw(@"fi_screen", @"fi_plain", format);
    busy = draw(@"fi_block", @"fi_busy", format);
    return all;
}

MetalFrameInterpolator::MetalFrameInterpolator() : m_state(std::make_unique<State>()) {}
MetalFrameInterpolator::~MetalFrameInterpolator() = default;

std::unique_ptr<MetalFrameInterpolator> MetalFrameInterpolator::create(void* device_ref, u32 pixel_format) {
    @autoreleasepool {
        id<MTLDevice> device = (__bridge id<MTLDevice>)device_ref;
        // Indirect dispatches and SIMD-group sums: every Apple GPU of a Mac.
        if (device == nil || ![device supportsFamily:MTLGPUFamilyApple7]) return nullptr;
        std::unique_ptr<MetalFrameInterpolator> made(new MetalFrameInterpolator());
        made->m_state->device = device;
        made->m_state->programs = programs_for(device, static_cast<MTLPixelFormat>(pixel_format));
        return made->m_state->programs != nullptr ? std::move(made) : nullptr;
    }
}

bool MetalFrameInterpolator::is_for(u32 width, u32 height) const noexcept {
    return m_state->shape.size[0] == width && m_state->shape.size[1] == height;
}

bool MetalFrameInterpolator::resize(u32 width, u32 height) {
    if (!handles(width, height)) return false;
    if (is_for(width, height)) return true;
    State& s = *m_state;
    @autoreleasepool {
        s.shape = {};
        bool all = true;
        const auto texture = [&](MTLPixelFormat format, u32 w, u32 h) {
            id<MTLTexture> made = make_texture(s.device, format, w, h);
            all = all && made != nil;
            return made;
        };
        for (u32 level = 0; level < kLevels; ++level) {
            const u32 scale = 2u << level;
            const u32 w = (width + scale - 1) / scale, h = (height + scale - 1) / scale;
            s.level_width[level] = w;
            s.level_height[level] = h;
            for (u32 which = 0; which < 2; ++which) {
                s.luminance[which][level] = texture(MTLPixelFormatR8Unorm, w, h);
                s.field[which][level] = texture(MTLPixelFormatRGBA16Float, (w + 3) / 4, (h + 3) / 4);
            }
        }
        const u32 across = (s.level_width[0] + 3) / 4, down = (s.level_height[0] + 3) / 4;
        const usize cells = usize{across} * down;
        for (u32 which = 0; which < 2; ++which) {
            s.calmed[which] = texture(MTLPixelFormatRGBA16Float, across, down);
            s.checked[which] = texture(MTLPixelFormatRGBA16Float, across, down);
            s.middle[which] = [s.device newBufferWithLength:cells * sizeof(u32) options:MTLResourceStorageModePrivate];
        }
        s.choice = texture(MTLPixelFormatRGBA16Float, across * 2, down * 2);
        s.fixed = make_texture(s.device, MTLPixelFormatR8Unorm, width, height,
                               MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        s.busy_blocks = [s.device newBufferWithLength:cells * sizeof(u32) options:MTLResourceStorageModePrivate];
        // One more than the slots: counts nobody reads.
        s.counters = [s.device newBufferWithLength:kCounterStride * (kSlots + 1) options:MTLResourceStorageModeShared];
        all = all && s.fixed != nil && s.middle[0] != nil && s.middle[1] != nil && s.busy_blocks != nil && s.counters != nil;
        if (!all) return false;
        s.shape = {{width, height}, {across, down}};
    }
    return true;
}

void MetalFrameInterpolator::State::encode_luminance(Encoder encoder, id<MTLTexture> frame, u32 which,
                                                     NSUInteger counters_at) {
    [encoder setTexture:frame atIndex:0];
    [encoder setTexture:luminance[1 - which][0] atIndex:1];
    [encoder setTexture:luminance[which][0] atIndex:2];
    [encoder setBuffer:counters offset:counters_at atIndex:0];
    run(encoder, programs->luma, level_width[0], level_height[0]);
    step(encoder);
    for (u32 level = 1; level < kLevels; ++level) {
        [encoder setTexture:luminance[which][level - 1] atIndex:0];
        [encoder setTexture:luminance[which][level] atIndex:1];
        run(encoder, programs->smaller, level_width[level], level_height[level]);
        step(encoder);
    }
}

void MetalFrameInterpolator::encode(void* command_buffer, void* earlier_ref, void* later_ref, void* out_ref,
                                    bool follows, u32 slot) {
    State& s = *m_state;
    if (s.shape.size[0] == 0 || slot >= kSlots) return;
    const Programs& programs = *s.programs;
    id<MTLCommandBuffer> commands = (__bridge id<MTLCommandBuffer>)command_buffer;
    id<MTLTexture> earlier = (__bridge id<MTLTexture>)earlier_ref;
    id<MTLTexture> later = (__bridge id<MTLTexture>)later_ref;
    id<MTLTexture> out = (__bridge id<MTLTexture>)out_ref;
    const NSUInteger counters_at = kCounterStride * slot;
    auto* const counters = reinterpret_cast<Counters*>(static_cast<u8*>(s.counters.contents) + counters_at);
    *counters = {0, {{0, 1, 1}}, {3, 0, 0, 0}, {4, 0, 0, 0}, 0, 0};

    Encoder encoder = [commands computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    encoder.label = @"vitreo:frame-generation";
    const u32 across = s.shape.cells[0], down = s.shape.cells[1];
    const auto wide = [](u32 cells) { return NSUInteger{(cells + 3) / 4}; };

    if (!follows) s.encode_luminance(encoder, earlier, s.newest, kCounterStride * kSlots);
    const u32 from = s.newest, to = 1 - s.newest;  // indices of the earlier and the later frame
    s.newest = to;
    [encoder setBuffer:s.middle[0] offset:0 atIndex:0];
    [encoder setBuffer:s.middle[1] offset:0 atIndex:1];
    run(encoder, programs.clear, usize{across} * down, 1);
    s.encode_luminance(encoder, later, to, counters_at);

    const u32 frames[2] = {from, to};
    [encoder setBuffer:s.counters offset:counters_at atIndex:0];
    for (u32 level = kLevels; level-- > 0;) {
        const Level constants{static_cast<float>(2u << level), level == 0 ? 0.0006f : 0.0012f};
        [encoder setBytes:&constants length:sizeof(constants) atIndex:1];
        for (u32 way = 0; way < 2; ++way) {
            [encoder setTexture:s.luminance[frames[way]][level] atIndex:0];
            [encoder setTexture:s.luminance[frames[1 - way]][level] atIndex:1];
            [encoder setTexture:s.field[way][std::min(level + 1, kLevels - 1)] atIndex:2];
            [encoder setTexture:s.field[way][level] atIndex:3];
            run(encoder, level == 0 ? programs.search_last : level == kLevels - 1 ? programs.search_first : programs.search,
                wide(s.level_width[level]), wide(s.level_height[level]));
        }
        step(encoder);
    }
    for (u32 way = 0; way < 2; ++way) {
        [encoder setTexture:s.field[way][0] atIndex:0];
        [encoder setTexture:s.calmed[way] atIndex:1];
        run(encoder, programs.median, across, down);
    }
    step(encoder);
    for (u32 way = 0; way < 2; ++way) {
        [encoder setTexture:s.calmed[way] atIndex:0];
        [encoder setTexture:s.calmed[1 - way] atIndex:1];
        [encoder setTexture:s.checked[way] atIndex:2];
        run(encoder, programs.check, across, down);
    }
    step(encoder);
    for (u32 way = 0; way < 2; ++way) {
        [encoder setTexture:s.checked[way] atIndex:0];
        [encoder setBuffer:s.middle[way] offset:0 atIndex:1];
        run(encoder, programs.project, across, down);
    }
    step(encoder);

    [encoder setTexture:s.luminance[from][0] atIndex:0];
    [encoder setTexture:s.luminance[to][0] atIndex:1];
    [encoder setTexture:s.checked[0] atIndex:2];
    [encoder setTexture:s.checked[1] atIndex:3];
    [encoder setTexture:s.choice atIndex:4];
    [encoder setBytes:&s.shape length:sizeof(s.shape) atIndex:1];
    [encoder setBuffer:s.busy_blocks offset:0 atIndex:2];
    [encoder setBuffer:s.middle[0] offset:0 atIndex:3];
    [encoder setBuffer:s.middle[1] offset:0 atIndex:4];
    run(encoder, programs.sort, across, down);
    step(encoder);
    run(encoder, programs.arguments, 1, 1);
    step(encoder);
    [encoder setComputePipelineState:programs.tiles];
    [encoder dispatchThreadgroupsWithIndirectBuffer:s.counters
                               indirectBufferOffset:counters_at + offsetof(Counters, tiles)
                              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [encoder endEncoding];

    const auto draw_into = [&](id<MTLTexture> target, MTLLoadAction load) {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = load;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> drawing = [commands renderCommandEncoderWithDescriptor:pass];
        drawing.label = @"vitreo:frame-generation picture";
        id<MTLTexture> const inputs[] = {earlier, later, s.checked[0], s.checked[1], s.choice};
        [drawing setFragmentTextures:inputs withRange:NSMakeRange(0, std::size(inputs))];
        [drawing setVertexBytes:&s.shape length:sizeof(s.shape) atIndex:1];
        [drawing setVertexBuffer:s.busy_blocks offset:0 atIndex:2];
        return drawing;
    };
    const auto draw_busy = [&](id<MTLRenderCommandEncoder> drawing, id<MTLRenderPipelineState> pipeline) {
        [drawing setRenderPipelineState:pipeline];
        [drawing drawPrimitives:MTLPrimitiveTypeTriangleStrip
                  indirectBuffer:s.counters
            indirectBufferOffset:counters_at + offsetof(Counters, quads)];
    };
    id<MTLRenderCommandEncoder> mask = draw_into(s.fixed, MTLLoadActionClear);
    draw_busy(mask, programs.covered);
    [mask endEncoding];
    id<MTLRenderCommandEncoder> picture = draw_into(out, MTLLoadActionDontCare);
    [picture setFragmentTexture:s.fixed atIndex:5];
    [picture setFragmentBytes:&s.shape length:sizeof(s.shape) atIndex:1];
    [picture setRenderPipelineState:programs.plain];
    [picture drawPrimitives:MTLPrimitiveTypeTriangle
              indirectBuffer:s.counters
        indirectBufferOffset:counters_at + offsetof(Counters, screen)];
    draw_busy(picture, programs.busy);
    [picture endEncoding];
}

MetalFrameInterpolator::Findings MetalFrameInterpolator::findings(u32 slot) const noexcept {
    const State& s = *m_state;
    if (slot >= kSlots || s.counters == nil) return {};
    const auto* const counters =
        reinterpret_cast<const Counters*>(static_cast<const u8*>(s.counters.contents) + kCounterStride * slot);
    return {s.shape.cells[0] * s.shape.cells[1], counters->changed, counters->unmatched,
            counters->busy, counters->screen.instanceCount != 0};
}

}  // namespace vitreo::graphics
