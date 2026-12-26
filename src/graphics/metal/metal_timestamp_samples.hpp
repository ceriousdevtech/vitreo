// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_timestamp_samples.hpp
/// @brief Timestamp queries answered at encoder boundaries, without a split.
///
/// D3D12 (Learn, "Timing"; ID3D12GraphicsCommandList::EndQuery with
/// D3D12_QUERY_TYPE_TIMESTAMP) and D3D11 TIMESTAMP queries report the GPU
/// time at which everything recorded before the query has finished. Metal on
/// Apple GPUs samples counters only at stage boundaries
/// (MTLCounterSamplingPointAtStageBoundary), not between draws, so the
/// submit queue used to end the open render pass AND commit the command
/// buffer at every timestamp, reading the buffer's GPUEndTime. An engine
/// that brackets its passes with GPU-stat timestamps then had its G-buffer
/// pass cut ~10 times a frame, every cut storing and reloading every target.
///
/// Here, once a timestamp has been recorded (activate()), every encoder the
/// command recorder opens that a timestamp with work after it follows in the
/// list being encoded also samples the GPU timestamp at the end of its work
/// (a sample is most of what a compute or blit encoder costs to open). A
/// timestamp after the list's last work reads the command buffer's end
/// (bind_end()). Any other timestamp binds to the latest such encoder of its
/// command buffer -- the one open at the query, or the last one closed before
/// it -- and reads, when the buffer completes, the latest end among every
/// sampled encoder up to that one, and every command buffer before it on the
/// queue. That is after all the work recorded before the query (and possibly
/// some of the open encoder's later draws: a later time, never an earlier
/// one), and timestamps stay ordered as they were recorded.
///
/// A timestamp cannot bind -- and the caller falls back to the old split --
/// when its command buffer has no sampled encoder yet, or ran work this
/// module did not sample (an unsampled encoder, a full sample buffer).

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo::graphics {
struct MetalTimestampCell;
}

namespace vitreo::graphics::timestamp_samples {

/// One command buffer's samples and the timestamps bound to them.
struct Batch;
struct BatchDeleter {
    void operator()(Batch* batch) const noexcept;
};
using BatchPtr = std::unique_ptr<Batch, BatchDeleter>;

/// Latched by the first timestamp query of the process when @p device
/// (id<MTLDevice>) samples timestamps at stage boundaries. False: the
/// device cannot, and timestamps keep splitting.
bool activate(void* device);
/// activate() has succeeded: encoders opened from now on sample their end.
[[nodiscard]] bool active() noexcept;

/// The encoder for the next render pass of @p command_buffer, created from
/// @p descriptor (MTLRenderPassDescriptor*) with an end-of-fragment sample,
/// or nil when it could not sample (then the caller creates it as before
/// and reports it with note_unsampled). Returns a +1 retained encoder.
void* begin_render(BatchPtr& batch, void* command_buffer, void* descriptor);
/// The same for a serial compute encoder (end-of-encoder sample).
void* begin_compute(BatchPtr& batch, void* command_buffer, bool concurrent = false);
/// The same for a blit encoder (end-of-encoder sample).
void* begin_blit(BatchPtr& batch, void* command_buffer);
/// Work the queue ran in this command buffer that no sample bounds: no
/// timestamp of this buffer may bind after it.
void note_unsampled(BatchPtr& batch);

/// Binds @p cell to the latest sampled encoder of @p batch. False when it
/// cannot (see the file comment): the caller answers it by splitting.
bool bind(BatchPtr& batch, const std::shared_ptr<MetalTimestampCell>& cell);
/// Binds @p cell to the end of the command buffer: nothing is recorded into
/// it after the timestamp.
void bind_end(BatchPtr& batch, const std::shared_ptr<MetalTimestampCell>& cell);

/// At commit: resolves @p batch (may be null) when @p command_buffer
/// (id<MTLCommandBuffer>) completes, and folds the buffer's GPUEndTime into
/// the queue's running time, so a later buffer's timestamps follow it.
/// Call only while active().
void attach(void* command_buffer, BatchPtr batch);

/// Timestamps answered at an encoder boundary / by a split, since start.
struct Counts {
    u64 sampled{0};
    u64 split{0};
    u64 encoders{0};  ///< that sampled their end
};
[[nodiscard]] Counts counts() noexcept;
void note_split() noexcept;

}  // namespace vitreo::graphics::timestamp_samples
