// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_fold_blits.mm
/// @brief VITREO_METAL_FOLD_BLITS (lever 2a): a copy or fill of up to 64 KiB
///        between dispatches runs as a dispatch in the open compute encoder,
///        ordered against the dispatches on both sides, in serial (D3D11 /
///        internal) and concurrent (D3D12, with ordering barriers) encoders.

#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include "graphics/metal/graphics_metal_switches.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

constexpr u32 kWords = 4096;  // 16 KiB

constexpr const char* kSource = R"(
#include <metal_stdlib>
using namespace metal;
// out[i] = in[i] * 3 + salt, slowly, so a dispatch overlaps what it may.
kernel void stage(const device uint* in [[buffer(0)]],
                  device uint* out [[buffer(1)]],
                  constant uint& salt [[buffer(2)]],
                  uint i [[thread_position_in_grid]]) {
    float f = float(i);
    for (int k = 0; k < 2000; ++k) f = fma(f, 1.0001f, 0.5f);
    out[i] = in[i] * 3u + salt + (f < 0.0f ? 1u : 0u);
}
)";

}  // namespace

TEST(FoldBlits, CopiesAndFillsBetweenDispatchesStayOrdered) {
    auto& backend = MetalDevice::instance();
    if (!backend.available()) GTEST_SKIP() << "no Metal device";
    id<MTLDevice> device = (__bridge id<MTLDevice>)backend.device_ptr();
    NSError* error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@(kSource) options:nil error:&error];
    ASSERT_NE(lib, nil);
    id<MTLComputePipelineState> stage = [device
        newComputePipelineStateWithFunction:[lib newFunctionWithName:@"stage"] error:&error];
    ASSERT_NE(stage, nil);
    auto& queue = MetalSubmitQueue::instance();
    for (const bool explicit_order : {false, true}) {
        id<MTLBuffer> b[4];
        for (auto& x : b) {
            x = [device newBufferWithLength:kWords * 4
                                    options:MTLResourceStorageModeShared |
                                            MTLResourceHazardTrackingModeUntracked];
        }
        auto* in = static_cast<u32*>(b[0].contents);
        for (u32 i = 0; i < kWords; ++i) in[i] = i;
        const auto dispatch = [&](id<MTLBuffer> src, id<MTLBuffer> dst, u32 salt) {
            CsCompute c{};
            c.pipeline = (__bridge void*)stage;
            c.buffers[0] = (__bridge void*)src;
            c.buffers[1] = (__bridge void*)dst;
            c.explicit_order = explicit_order;
            c.constants.resize(4);
            std::memcpy(c.constants.data(), &salt, 4);
            c.tx = 64;
            c.ty = c.tz = 1;
            c.gx = kWords / 64;
            c.gy = c.gz = 1;
            // The inline constants land at BACKEND_INLINE_CONSTANT_BUFFER_INDEX;
            // bind salt at 2 as bytes through a buffer instead.
            id<MTLBuffer> s = [device newBufferWithBytes:&salt length:4
                                                 options:MTLResourceStorageModeShared];
            c.buffers[2] = (__bridge_retained void*)s;
            c.constants.clear();
            queue.record_compute(std::move(c));
        };
        const auto barrier = [&] {
            if (explicit_order) queue.record_ordering_barrier();
        };
        const u64 before = queue.folded_blits();
        dispatch(b[0], b[1], 7);                       // b1 = 3i + 7
        barrier();
        queue.record_copy_buffer((__bridge void*)b[1], (__bridge void*)b[2],
                                 kWords * 4);           // b2 = b1
        barrier();
        dispatch(b[2], b[3], 1);                       // b3 = 3 b2 + 1
        barrier();
        queue.record_fill_buffer((__bridge void*)b[3], 1024 * 4, 1024 * 4, 0x01);
        barrier();
        dispatch(b[3], b[1], 2);                       // b1 = 3 b3 + 2
        ASSERT_TRUE(queue.wait_for_generation(queue.submit()));
        const auto* out = static_cast<const u32*>(b[1].contents);
        for (u32 i = 0; i < kWords; ++i) {
            const u32 b3 = (i >= 1024 && i < 2048) ? 0x01010101u
                                                   : (3u * i + 7u) * 3u + 1u;
            ASSERT_EQ(out[i], b3 * 3u + 2u) << "explicit " << explicit_order
                                            << " word " << i;
        }
        const bool enabled =
            switches::graphics_metal::metal_fold_blits.enabled();
        // Both fold unless the encoder budget (kMaxEncodersPerCommit, carried
        // over from earlier work on the queue) ends the encoder first.
        if (enabled) {
            EXPECT_GE(queue.folded_blits() - before, 1u) << "explicit " << explicit_order;
        } else {
            EXPECT_EQ(queue.folded_blits() - before, 0u);
        }
    }
}
