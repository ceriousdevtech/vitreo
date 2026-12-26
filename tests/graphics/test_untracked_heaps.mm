// SPDX-License-Identifier: LGPL-2.1-only

/// @file test_untracked_heaps.mm
/// @brief VITREO_METAL_UNTRACKED_HEAPS (lever 4): the buffer of an explicitly
///        ordered (D3D12) buffers-only heap is untracked; a heap that may
///        hold textures stays tracked (a placed texture inherits the heap's
///        mode, and render targets need tracking), as does a heap without
///        the flag (D3D11, Vulkan); a private untracked heap is zero before
///        anything uses it.

#import <Metal/Metal.h>
#include <gtest/gtest.h>

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/backend_memory.hpp"
#include "graphics/metal/metal_backend_buffer.hpp"
#include "graphics/metal/metal_backend_texture_2d.hpp"
#include "graphics/metal/metal_device.hpp"
#include "graphics/metal/metal_submit_queue.hpp"

#include <vector>

using namespace vitreo;
using namespace vitreo::graphics;

namespace {

id<MTLBuffer> heap_buffer(BackendHeap& heap) {
    return (__bridge id<MTLBuffer>)static_cast<MetalBackendBuffer*>(
               heap.buffer())->native_handle();
}

}  // namespace

TEST(UntrackedHeaps, ExplicitlyOrderedHeapBuffersAreUntrackedOthersTracked) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    for (const bool buffers_only : {false, true}) {
        for (const bool cpu : {false, true}) {
            BackendHeapDesc hd{};
            hd.size = 1u << 20;
            hd.buffers_only = buffers_only;
            hd.cpu_visible = cpu;
            hd.explicit_ordering = true;
            auto ordered = device.create_heap(hd);
            hd.explicit_ordering = false;
            auto plain = device.create_heap(hd);
            ASSERT_TRUE(ordered && ordered->valid() && plain && plain->valid());
            id<MTLBuffer> a = heap_buffer(*ordered);
            id<MTLBuffer> b = heap_buffer(*plain);
            ASSERT_NE(a, nil);
            ASSERT_NE(b, nil);
            // The CPU-visible buffers-only heap wraps host memory with
            // newBufferWithBytesNoCopy, untouched by this lever.
            if (!buffers_only) {
                EXPECT_EQ(a.hazardTrackingMode, MTLHazardTrackingModeTracked)
                    << cpu;
            } else if (!cpu) {
                EXPECT_EQ(a.hazardTrackingMode, MTLHazardTrackingModeUntracked);
            }
            EXPECT_EQ(b.hazardTrackingMode, MTLHazardTrackingModeTracked)
                << buffers_only << cpu;
        }
    }
}

TEST(UntrackedHeaps, TexturesPlacedInAnExplicitlyOrderedHeapStayTracked) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    BackendHeapDesc hd{};
    hd.size = 4u << 20;
    hd.explicit_ordering = true;
    auto heap = device.create_heap(hd);
    ASSERT_TRUE(heap && heap->valid());
    BackendTexture2DDesc td{};
    td.width = td.height = 64;
    td.mip_levels = td.array_size = 1;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.render_target = true;
    td.shader_resource = true;
    td.heap = heap.get();
    td.heap_offset = 0;
    auto t = device.create_texture_2d(td, nullptr, 0);
    if (!t || !t->valid()) GTEST_SKIP() << "no Metal placement heaps";
    id<MTLTexture> tex = (__bridge id<MTLTexture>)static_cast<
        MetalBackendTexture2D*>(t.get())->native_handle();
    EXPECT_EQ(tex.hazardTrackingMode, MTLHazardTrackingModeTracked);
}

TEST(UntrackedHeaps, PrivateUntrackedHeapIsZeroBeforeFirstUse) {
    auto& device = MetalDevice::instance();
    if (!device.available()) GTEST_SKIP() << "no Metal device";
    id<MTLDevice> mtl = (__bridge id<MTLDevice>)device.device_ptr();
    id<MTLCommandQueue> queue =
        (__bridge id<MTLCommandQueue>)device.command_queue_ptr();
    for (int round = 0; round < 8; ++round) {
        BackendHeapDesc hd{};
        // Dirty memory first, so a recycled allocation shows a missed fill.
        {
            BackendHeapDesc junk{};
            junk.size = 8u << 20;
            junk.buffers_only = true;
            auto dirty = device.create_heap(junk);
            ASSERT_TRUE(dirty && dirty->valid());
            id<MTLBuffer> d = heap_buffer(*dirty);
            id<MTLCommandBuffer> fill = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b = [fill blitCommandEncoder];
            [b fillBuffer:d range:NSMakeRange(0, junk.size) value:0x5A];
            [b endEncoding];
            [fill commit];
            [fill waitUntilCompleted];
        }
        hd.size = 8u << 20;
        hd.buffers_only = true;
        hd.explicit_ordering = true;
        auto heap = device.create_heap(hd);
        ASSERT_TRUE(heap && heap->valid());
        // The fill is on the submit stream (ordered there by its barriers);
        // this check reads from outside it, so flush the stream first.
        auto& stream = MetalSubmitQueue::instance();
        ASSERT_TRUE(stream.wait_for_generation(stream.submit()));
        id<MTLBuffer> src = heap_buffer(*heap);
        id<MTLBuffer> out = [mtl newBufferWithLength:hd.size
                                             options:MTLResourceStorageModeShared];
        std::memset(out.contents, 0xAB, hd.size);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:out
           destinationOffset:0 size:hd.size];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const auto* bytes = static_cast<const u8*>(out.contents);
        usize nonzero = 0;
        for (usize i = 0; i < hd.size; ++i) nonzero += bytes[i] != 0;
        EXPECT_EQ(nonzero, 0u) << "round " << round;
    }
}
