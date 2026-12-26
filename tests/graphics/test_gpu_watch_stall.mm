// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_gpu_watch_stall.mm
/// @brief The GPU watchdog does not terminate the process for a command
///        buffer the GPU has not started (TDR times out executing work only).

#import <Metal/Metal.h>

#include <gtest/gtest.h>

#include "graphics/metal/metal_gpu_watch.hpp"

#include <chrono>
#include <thread>
#include <utility>

using namespace vitreo::graphics;

// The report may be written when nobody else holds the pipelines any more.
TEST(GpuWatch, SummaryNamesPipelinesByTheirLabelsAndKeepsThem) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) GTEST_SKIP() << "no Metal device";
    id<MTLLibrary> library = [device newLibraryWithSource:@"kernel void k(device uint* b [[buffer(0)]]) { b[0] = 1; }"
                                                  options:nil
                                                    error:nil];
    ASSERT_TRUE(library != nil);
    const auto pipeline = [&](NSString* label) -> CFTypeRef {
        MTLComputePipelineDescriptor* desc = [[MTLComputePipelineDescriptor alloc] init];
        desc.computeFunction = [library newFunctionWithName:@"k"];
        if (label != nil) desc.label = label;
        return (__bridge CFTypeRef)[device newComputePipelineStateWithDescriptor:desc options:0 reflection:nil error:nil];
    };
    const CFTypeRef first = pipeline(@"vs:1/fs:2"), second = pipeline(@"cs:3"), same = pipeline(@"cs:3"),
                    unnamed = pipeline(nil);
    ASSERT_TRUE(first && second && same && unnamed);
    const CFIndex held = CFGetRetainCount(first);
    {
        gpu_watch::Summary summary;
        summary.pass(64, 32, true);
        for (const CFTypeRef state : {first, first, second, same, unnamed, first}) summary.pipeline(const_cast<void*>(state));
        summary.pipeline(nullptr);
        EXPECT_EQ(CFGetRetainCount(first), held + 2);
        const gpu_watch::Summary moved = std::move(summary);
        EXPECT_EQ(CFGetRetainCount(first), held + 2);
        EXPECT_EQ(moved.str(), "pass64x32 vs:1/fs:2 cs:3 vs:1/fs:2");
    }
    EXPECT_EQ(CFGetRetainCount(first), held);
}

TEST(GpuWatch, CommandBufferWaitingOnAnUnsignaledEventOutlivesTheHangLimit) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) GTEST_SKIP() << "no Metal device";
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLCommandBuffer> blocked = [queue commandBuffer];
    [blocked encodeWaitForEvent:event value:1];
    gpu_watch::track_and_commit((__bridge void*)blocked, gpu_watch::Summary("pass1x1"), {{(__bridge void*)event, 1}});
    // Past the watchdog's 8 s limit for executing work, the process is still
    // here (reaching the expectations below is the check). Metal ends an
    // unsatisfied wait itself with kIOGPUCommandBufferCallbackErrorTimeout.
    std::this_thread::sleep_for(std::chrono::milliseconds(9500));
    event.signaledValue = 1;
    [blocked waitUntilCompleted];
    EXPECT_TRUE(blocked.status == MTLCommandBufferStatusCompleted || blocked.status == MTLCommandBufferStatusError)
        << static_cast<long>(blocked.status);
}
