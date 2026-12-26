// SPDX-License-Identifier: LGPL-2.1-only

#include "graphics/metal/metal_timestamp_samples.hpp"

#include "graphics/metal/metal_submit_queue.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <utility>
#include <vector>

namespace vitreo::graphics::timestamp_samples {

struct Batch {
    void* samples{nullptr};  // retained id<MTLCounterSampleBuffer>
    u32 capacity{0};
    u32 used{0};
    /// Work ran that no sample bounds: nothing of this buffer binds.
    bool unsampled{false};
    /// Each bound timestamp and the sample count before which its value is
    /// read (every sample of the encoder it bound to, and of the earlier ones).
    std::vector<std::pair<u32, std::shared_ptr<MetalTimestampCell>>> bound;
    /// sampleTimestamps:gpuTimestamp: when the batch began (CPU, GPU).
    MTLTimestamp cpu0{0};
    MTLTimestamp gpu0{0};
    void* device{nullptr};  // id<MTLDevice>, not retained (lives as long as the queue)
    ~Batch();
};

namespace {

struct State {
    std::mutex mutex;
    void* device{nullptr};       // id<MTLDevice>, retained
    void* counter_set{nullptr};  // id<MTLCounterSet>, retained
    u32 samples_per_buffer{0};
    std::vector<void*> pool;     // retained id<MTLCounterSampleBuffer>
};

State& state() {
    static State* s = new State();
    return *s;
}

std::atomic<bool> g_active{false};
std::atomic<bool> g_tried{false};
/// The latest GPU end (host ns) of every command buffer resolved so far:
/// a timestamp of a later buffer is never earlier than the work before it.
std::atomic<u64> g_queue_end_ns{0};
std::atomic<u64> g_sampled{0};
std::atomic<u64> g_split{0};
std::atomic<u64> g_encoders{0};

void raise_to(std::atomic<u64>& target, u64 value) {
    u64 seen = target.load(std::memory_order_relaxed);
    while (seen < value &&
           !target.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
    }
}

/// Room for @p count more samples in @p batch, taking a sample buffer from
/// the pool on first use. The first index, or -1 (the caller then marks the
/// batch unsampled).
long reserve(BatchPtr& batch, u32 count) {
    if (!batch) batch.reset(new Batch());
    if (batch->unsampled) return -1;
    State& s = state();
    if (batch->samples == nullptr) {
        std::lock_guard lock(s.mutex);
        if (s.device == nullptr) return -1;
        if (!s.pool.empty()) {
            batch->samples = s.pool.back();
            s.pool.pop_back();
        } else {
            MTLCounterSampleBufferDescriptor* desc =
                [[MTLCounterSampleBufferDescriptor alloc] init];
            desc.counterSet = (__bridge id<MTLCounterSet>)s.counter_set;
            desc.storageMode = MTLStorageModeShared;
            desc.sampleCount = s.samples_per_buffer;
            id<MTLCounterSampleBuffer> made = [(__bridge id<MTLDevice>)s.device
                newCounterSampleBufferWithDescriptor:desc
                                               error:nil];
            if (made == nil) return -1;
            batch->samples = (__bridge_retained void*)made;
        }
        batch->capacity = s.samples_per_buffer;
        batch->device = s.device;
        [(__bridge id<MTLDevice>)s.device sampleTimestamps:&batch->cpu0
                                              gpuTimestamp:&batch->gpu0];
    }
    if (batch->used + count > batch->capacity) return -1;
    const long first = static_cast<long>(batch->used);
    batch->used += count;
    g_encoders.fetch_add(1, std::memory_order_relaxed);
    return first;
}

/// A GPU timestamp of @p batch on the host clock in nanoseconds (the clock
/// GetTimestampFrequency and GPUEndTime use), through the pair sampled when
/// the batch began and @p cpu1 / @p gpu1 sampled at its completion.
u64 to_host_ns(const Batch& batch, u64 gpu, MTLTimestamp cpu1, MTLTimestamp gpu1) {
    if (batch.gpu0 == batch.cpu0 && gpu1 == cpu1) return gpu;  // one clock (Apple GPUs)
    if (gpu1 <= batch.gpu0) return batch.cpu0 + (gpu - batch.gpu0);
    const long double scale = static_cast<long double>(cpu1 - batch.cpu0) /
                              static_cast<long double>(gpu1 - batch.gpu0);
    const long double delta = static_cast<long double>(static_cast<i64>(gpu - batch.gpu0));
    return batch.cpu0 + static_cast<u64>(std::llround(static_cast<double>(delta * scale)));
}

bool valid(u64 t) { return t != MTLCounterErrorValue && t != 0; }

}  // namespace

Batch::~Batch() {
    if (samples == nullptr) return;
    State& s = state();
    std::lock_guard lock(s.mutex);
    s.pool.push_back(samples);
}

void BatchDeleter::operator()(Batch* batch) const noexcept { delete batch; }

bool activate(void* device) {
    if (g_active.load(std::memory_order_acquire)) return true;
    if (g_tried.exchange(true)) return g_active.load(std::memory_order_acquire);
    id<MTLDevice> dev = (__bridge id<MTLDevice>)device;
    if (dev == nil ||
        ![dev supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
        return false;
    }
    id<MTLCounterSet> timestamps = nil;
    for (id<MTLCounterSet> set in dev.counterSets) {
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) {
            timestamps = set;
            break;
        }
    }
    if (timestamps == nil) return false;
    State& s = state();
    std::lock_guard lock(s.mutex);
    for (u32 count : {1024u, 256u}) {
        MTLCounterSampleBufferDescriptor* desc =
            [[MTLCounterSampleBufferDescriptor alloc] init];
        desc.counterSet = timestamps;
        desc.storageMode = MTLStorageModeShared;
        desc.sampleCount = count;
        id<MTLCounterSampleBuffer> probe =
            [dev newCounterSampleBufferWithDescriptor:desc error:nil];
        if (probe != nil) {
            s.samples_per_buffer = count;
            s.pool.push_back((__bridge_retained void*)probe);
            break;
        }
    }
    if (s.samples_per_buffer == 0) return false;
    s.device = (__bridge_retained void*)dev;
    s.counter_set = (__bridge_retained void*)timestamps;
    g_active.store(true, std::memory_order_release);
    return true;
}

bool active() noexcept { return g_active.load(std::memory_order_acquire); }

void* begin_render(BatchPtr& batch, void* command_buffer, void* descriptor) {
    // The end of the vertex AND the fragment stage: a pass may run either
    // stage last (a depth-only pass has no fragment work to sample).
    const long first = reserve(batch, 2);
    if (first < 0) return nullptr;
    MTLRenderPassDescriptor* desc = (__bridge MTLRenderPassDescriptor*)descriptor;
    MTLRenderPassSampleBufferAttachmentDescriptor* attach =
        desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)batch->samples;
    attach.startOfVertexSampleIndex = MTLCounterDontSample;
    attach.endOfVertexSampleIndex = static_cast<NSUInteger>(first);
    attach.startOfFragmentSampleIndex = MTLCounterDontSample;
    attach.endOfFragmentSampleIndex = static_cast<NSUInteger>(first + 1);
    id<MTLRenderCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer renderCommandEncoderWithDescriptor:desc];
    // The descriptor may be reused for a pass that samples nothing.
    attach.sampleBuffer = nil;
    attach.endOfVertexSampleIndex = MTLCounterDontSample;
    attach.endOfFragmentSampleIndex = MTLCounterDontSample;
    return enc != nil ? (__bridge_retained void*)enc : nullptr;
}

void* begin_compute(BatchPtr& batch, void* command_buffer, bool concurrent) {
    const long first = reserve(batch, 1);
    if (first < 0) return nullptr;
    MTLComputePassDescriptor* desc = [MTLComputePassDescriptor computePassDescriptor];
    desc.dispatchType = concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial;
    MTLComputePassSampleBufferAttachmentDescriptor* attach = desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)batch->samples;
    attach.startOfEncoderSampleIndex = MTLCounterDontSample;
    attach.endOfEncoderSampleIndex = static_cast<NSUInteger>(first);
    id<MTLComputeCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer computeCommandEncoderWithDescriptor:desc];
    return enc != nil ? (__bridge_retained void*)enc : nullptr;
}

void* begin_blit(BatchPtr& batch, void* command_buffer) {
    const long first = reserve(batch, 1);
    if (first < 0) return nullptr;
    MTLBlitPassDescriptor* desc = [MTLBlitPassDescriptor blitPassDescriptor];
    MTLBlitPassSampleBufferAttachmentDescriptor* attach = desc.sampleBufferAttachments[0];
    attach.sampleBuffer = (__bridge id<MTLCounterSampleBuffer>)batch->samples;
    attach.startOfEncoderSampleIndex = MTLCounterDontSample;
    attach.endOfEncoderSampleIndex = static_cast<NSUInteger>(first);
    id<MTLBlitCommandEncoder> enc =
        [(__bridge id<MTLCommandBuffer>)command_buffer blitCommandEncoderWithDescriptor:desc];
    return enc != nil ? (__bridge_retained void*)enc : nullptr;
}

void note_unsampled(BatchPtr& batch) {
    if (!batch) batch.reset(new Batch());
    batch->unsampled = true;
}

bool bind(BatchPtr& batch, const std::shared_ptr<MetalTimestampCell>& cell) {
    if (!batch || batch->unsampled || batch->used == 0 || !cell) return false;
    batch->bound.emplace_back(batch->used, cell);
    g_sampled.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void bind_end(BatchPtr& batch, const std::shared_ptr<MetalTimestampCell>& cell) {
    if (!batch) batch.reset(new Batch());
    batch->bound.emplace_back(0u, cell);  // no sample: attach() reads the buffer's end
    g_sampled.fetch_add(1, std::memory_order_relaxed);
}

void attach(void* command_buffer, BatchPtr batch) {
    Batch* raw = batch.release();
    [(__bridge id<MTLCommandBuffer>)command_buffer
        addCompletedHandler:^(id<MTLCommandBuffer> completed) {
          BatchPtr owned(raw);
          const u64 end_ns = completed.GPUEndTime > 0.0
              ? static_cast<u64>(std::llround(completed.GPUEndTime * 1e9))
              : 0;
          const u64 before = g_queue_end_ns.load(std::memory_order_relaxed);
          u64 latest = std::max(before, end_ns);
          if (owned && !owned->bound.empty()) {
              std::vector<u64> prefix(owned->used, before);
              std::vector<u8> sampled(owned->used, 0);  // a valid sample at or before i
              if (owned->samples != nullptr && owned->used != 0) {
                  id<MTLCounterSampleBuffer> buf =
                      (__bridge id<MTLCounterSampleBuffer>)owned->samples;
                  NSData* data = [buf resolveCounterRange:NSMakeRange(0, owned->used)];
                  MTLTimestamp cpu1 = 0;
                  MTLTimestamp gpu1 = 0;
                  [(__bridge id<MTLDevice>)owned->device sampleTimestamps:&cpu1
                                                            gpuTimestamp:&gpu1];
                  const auto* results =
                      data != nil ? static_cast<const MTLCounterResultTimestamp*>(data.bytes)
                                  : nullptr;
                  const usize count =
                      data != nil ? data.length / sizeof(MTLCounterResultTimestamp) : 0;
                  u64 running = before;
                  u8 any = 0;
                  for (u32 i = 0; i < owned->used; ++i) {
                      if (i < count && valid(results[i].timestamp)) {
                          running = std::max(
                              running, to_host_ns(*owned, results[i].timestamp, cpu1, gpu1));
                          any = 1;
                      }
                      prefix[i] = running;
                      sampled[i] = any;
                  }
              }
              for (auto& [upto, cell] : owned->bound) {
                  // No valid sample up to its encoder, or bind_end: the
                  // buffer's end is after everything in it. (By a clock that
                  // may be a tick behind the samples': not before the
                  // timestamps recorded earlier.)
                  const bool known = upto != 0 && sampled[upto - 1] != 0;
                  u64 value = known ? prefix[upto - 1] : latest;
                  latest = std::max(latest, value);
                  cell->gpu_ns.store(value, std::memory_order_relaxed);
                  cell->done.store(true, std::memory_order_release);
              }
          }
          raise_to(g_queue_end_ns, latest);
        }];
}

Counts counts() noexcept {
    return {g_sampled.load(std::memory_order_relaxed),
            g_split.load(std::memory_order_relaxed),
            g_encoders.load(std::memory_order_relaxed)};
}

void note_split() noexcept { g_split.fetch_add(1, std::memory_order_relaxed); }

}  // namespace vitreo::graphics::timestamp_samples
