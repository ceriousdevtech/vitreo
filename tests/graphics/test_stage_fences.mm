// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_stage_fences.mm
/// @brief VITREO_METAL_STAGE_FENCES (lever 2b): after a fragment-only
///        ordering barrier a render encoder's fragment stage still sees the
///        writes before that barrier, and its vertex stage the writes before
///        the last all-stage barrier, through chains of fragment-only
///        barriers. The buffers are untracked, so only the fences order them.

#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include "graphics/metal/metal_command.hpp"
#include "graphics/metal/metal_device.hpp"

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr const char* kSource = R"(
#include <metal_stdlib>
using namespace metal;
// Slow on purpose: a write that lands late if nothing waits for it.
kernel void slow_store(device uint* out [[buffer(0)]],
                       constant uint& value [[buffer(1)]],
                       uint i [[thread_position_in_grid]]) {
    uint acc = value;
    for (uint n = 0; n < 20000u; ++n) acc = acc * 1664525u + 1013904223u;
    if (i == 0) out[0] = value + (acc & 0u);
}
struct V { float4 pos [[position]]; uint v [[flat]]; };
vertex V vs(uint vid [[vertex_id]], device const uint* vin [[buffer(0)]]) {
    const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
    V o; o.pos = float4(p[vid], 0, 1); o.v = vin[0]; return o;
}
fragment uint4 fs(V in [[stage_in]], device const uint* fin [[buffer(0)]]) {
    return uint4(in.v * 1000u + fin[0], 0, 0, 0);
}
)";

}  // namespace

TEST(StageFences, VertexAndFragmentStagesSeeWritesOrderedByTheirBarriers) {
    auto& backend = MetalDevice::instance();
    if (!backend.available()) GTEST_SKIP() << "no Metal device";
    id<MTLDevice> device = (__bridge id<MTLDevice>)backend.device_ptr();
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    ASSERT_NE(lib, nil) << error.localizedDescription.UTF8String;
    id<MTLComputePipelineState> store = [device
        newComputePipelineStateWithFunction:[lib newFunctionWithName:@"slow_store"]
                                      error:&error];
    ASSERT_NE(store, nil);
    MTLRenderPipelineDescriptor* rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
    id<MTLRenderPipelineState> draw = [device newRenderPipelineStateWithDescriptor:rpd
                                                                             error:&error];
    ASSERT_NE(draw, nil) << error.localizedDescription.UTF8String;
    const MTLResourceOptions untracked =
        MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    id<MTLBuffer> vbuf = [device newBufferWithLength:16 options:untracked];
    id<MTLBuffer> fbuf[3];
    for (auto& b : fbuf) b = [device newBufferWithLength:16 options:untracked];
    MTLTextureDescriptor* td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> rts[3];
    for (auto& t : rts) t = [device newTextureWithDescriptor:td];

    MetalCommandRecorder recorder(backend.command_queue_ptr());
    const auto store_value = [&](id<MTLBuffer> out, u32 value) {
        recorder.begin_compute(true);
        recorder.set_compute_pipeline((__bridge void*)store);
        recorder.set_compute_buffer((__bridge void*)out, 0, 0);
        recorder.set_compute_bytes(&value, 4, 1);
        recorder.dispatch(64, 1, 1, 64, 1, 1);
        recorder.end_compute();
    };
    const auto render = [&](id<MTLTexture> rt, id<MTLBuffer> fin) {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = rt;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        recorder.begin_render_pass((__bridge void*)pass);
        recorder.set_render_pipeline((__bridge void*)draw);
        recorder.set_viewport(0, 0, 4, 4, 0, 1);
        recorder.set_vertex_buffer((__bridge void*)vbuf, 0, 0);
        recorder.set_fragment_buffer((__bridge void*)fin, 0, 0);
        recorder.draw(3 /* MTLPrimitiveTypeTriangle */, 3, 0);
        recorder.end_render_pass();
    };
    const auto pixel = [](id<MTLTexture> t) {
        u32 v = 0;
        [t getBytes:&v bytesPerRow:16 fromRegion:MTLRegionMake2D(1, 1, 1, 1) mipmapLevel:0];
        return v;
    };
    for (u32 round = 1; round <= 40; ++round) {
        recorder.begin();
        recorder.ordering_barrier();
        store_value(vbuf, round);              // vertex input
        recorder.ordering_barrier();           // all stages
        store_value(fbuf[0], round + 1);       // fragment input
        recorder.ordering_barrier(true);       // fragment consumers only
        render(rts[0], fbuf[0]);
        store_value(fbuf[1], round + 2);
        recorder.ordering_barrier(true);       // a second fragment-only link
        render(rts[1], fbuf[1]);
        store_value(fbuf[2], round + 3);
        recorder.ordering_barrier(true);
        recorder.ordering_barrier();           // widened to every stage
        render(rts[2], fbuf[2]);
        recorder.commit_and_wait();
        EXPECT_EQ(pixel(rts[0]), round * 1000u + round + 1) << round;
        EXPECT_EQ(pixel(rts[1]), round * 1000u + round + 2) << round;
        EXPECT_EQ(pixel(rts[2]), round * 1000u + round + 3) << round;
    }
}
