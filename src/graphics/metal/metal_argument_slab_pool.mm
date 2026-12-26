// SPDX-License-Identifier: LGPL-2.1-only

/// @file metal_argument_slab_pool.mm
/// @brief MetalArgumentSlabPool: descriptor-table versions as slab slices.

#import <Metal/Metal.h>
#import <CoreFoundation/CoreFoundation.h>

#include "graphics/metal/metal_argument_slab_pool.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <numeric>

namespace vitreo::graphics {

MetalArgumentSlab::~MetalArgumentSlab() {
    if (buffer != nullptr) CFRelease(buffer);
}

MetalArgumentSlabPool& MetalArgumentSlabPool::instance() {
    // Leaked: slabs may still be bound by work in flight at exit.
    static auto* pool = new MetalArgumentSlabPool();
    return *pool;
}

std::shared_ptr<MetalArgumentSlab> MetalArgumentSlabPool::allocate(
    void* device, usize capacity) {
    @autoreleasepool {
        id<MTLBuffer> buffer = [(__bridge id<MTLDevice>)device
            newBufferWithLength:capacity
                        options:MTLResourceStorageModeShared];
        if (buffer == nil || [buffer contents] == nullptr) return nullptr;
        auto slab = std::make_shared<MetalArgumentSlab>();
        slab->contents = static_cast<u8*>([buffer contents]);
        slab->capacity = capacity;
        slab->buffer = (__bridge_retained void*)buffer;
        return slab;
    }
}

std::shared_ptr<MetalArgumentSlab> MetalArgumentSlabPool::reusable(
    Pool& pool, u64 completed) {
    // Filled oldest first, so tags roughly ascend: stop at the first slab
    // still in flight. A retired slab a holder still pins (a clean table
    // will hand its slice out again) moves to the back instead of blocking
    // the ones behind it; a few such hops bound the walk.
    constexpr int kPinnedHops = 4;
    int hops = 0;
    while (!pool.full.empty()) {
        std::shared_ptr<MetalArgumentSlab>& front = pool.full.front();
        if (front->tag.load(std::memory_order_acquire) > completed) {
            return nullptr;
        }
        if (front.use_count() == 1) {
            auto slab = std::move(front);
            pool.full.pop_front();
            slab->used = 0;
            slab->tag.store(0, std::memory_order_relaxed);
            return slab;
        }
        if (++hops > kPinnedHops) return nullptr;
        auto pinned = std::move(front);
        pool.full.pop_front();
        pool.full.push_back(std::move(pinned));
    }
    return nullptr;
}

MetalArgumentSlice MetalArgumentSlabPool::acquire(void* device, usize bytes,
                                                  u64 tag, u64 completed) {
    if (device == nullptr || bytes == 0 || bytes % sizeof(u64) != 0) return {};
    static std::atomic<unsigned> next_shard{0};
    thread_local const unsigned shard_index =
        next_shard.fetch_add(1, std::memory_order_relaxed) % kShards;
    Shard& shard = m_shards[shard_index];
    std::lock_guard<std::mutex> lock(shard.mu);
    DevicePools& pools = shard.devices[device];
    if (pools.alignment == 0) {
        @autoreleasepool {
            id<MTLDevice> mtl = (__bridge id<MTLDevice>)device;
            // A table binds as a buffer of pointer-sized words: its offset
            // must satisfy the argument-buffer alignment the driver reports
            // for one pointer argument, and the 256-byte buffer-offset
            // alignment constant-address-space bindings need on macOS GPUs
            // (Metal Feature Set Tables, "Minimum constant buffer offset
            // alignment"). Use the least multiple of both.
            MTLArgumentDescriptor* arg = [MTLArgumentDescriptor argumentDescriptor];
            arg.dataType = MTLDataTypePointer;
            arg.access = MTLArgumentAccessReadOnly;
            arg.index = 0;
            arg.arrayLength = 1;
            id<MTLArgumentEncoder> encoder =
                [mtl newArgumentEncoderWithArguments:@[ arg ]];
            const usize native = encoder != nil ? [encoder alignment] : 0;
            if (native == 0) return {};
            constexpr usize kOffsetQuantum = 256;
            pools.alignment = std::lcm(kOffsetQuantum, native);
            pools.max_length = [mtl maxBufferLength];
            pools.ordinary.slab_bytes = std::max(kSlabBytes, pools.alignment);
        }
    }
    if (bytes > pools.max_length) return {};
    const usize pad = (pools.alignment - bytes % pools.alignment) % pools.alignment;
    // Near maxBufferLength the padded stride may not fit, while the table
    // itself does at offset zero of a slab of its own size.
    const usize stride = bytes > pools.max_length - pad ? bytes : bytes + pad;
    Pool* pool = &pools.ordinary;
    if (stride > pools.ordinary.slab_bytes) {
        pool = &pools.large[stride];
        pool->slab_bytes = stride;
    }
    if (!pool->current || stride > pool->current->capacity - pool->current->used) {
        if (pool->current) pool->full.push_back(std::move(pool->current));
        pool->current = reusable(*pool, completed);
        if (!pool->current) pool->current = allocate(device, pool->slab_bytes);
        if (!pool->current) return {};
    }
    MetalArgumentSlab& slab = *pool->current;
    MetalArgumentSlice slice;
    slice.offset = slab.used;
    slab.used += stride;
    slab.retag(tag);
    slice.slab = pool->current;
    return slice;
}

}  // namespace vitreo::graphics
