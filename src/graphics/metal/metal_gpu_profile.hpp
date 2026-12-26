#pragma once

/// @file metal_gpu_profile.hpp
/// @brief Where the GPU's time goes, one encoder at a time.
///
/// `VITREO_GPU_WATCH_STATS` says how busy the GPU is. This says which work
/// keeps it busy. With `VITREO_GPU_PROFILE=1`, every render, compute and blit
/// encoder the recorder opens is created with a timestamp counter sample
/// buffer attached at its stage boundaries. On devices with command-boundary
/// sampling, pairs of explicit samples bracket render draws and ordered
/// compute replays. Coarse timing leaves normal encoder grouping intact.
/// `VITREO_GPU_PROFILE_DISPATCH=1` also brackets regular logical dispatches
/// on those devices and labels them by kernel and dispatch form. This
/// detailed mode disables compute encoder batching.
///
/// When a command buffer completes, its samples are resolved and added to a
/// table keyed by what the pass IS: its attachments (size, pixel formats,
/// load/store actions) and its first pipeline, or the kernel for compute.
/// For a compute encoder with multiple kernels, its time is for the whole
/// batch and those kernels' dispatch counts are listed separately.
/// Every `VITREO_GPU_PROFILE_SECONDS` (default 5) the table is written to
/// stderr as `[gpu-profile]` lines, heaviest first, and reset.
///
/// Pipeline labels are `vs:<hash>/fs:<hash>` or `cs:<hash>`, the same tags
/// that `VITREO_DUMP_MSL_DIR` names the translated MSL files with.
/// `VITREO_GPU_PROFILE_RENDER_IDS=1` labels sampled render encoders and logs
/// their draw counts, per-corner cull counts and pipeline mix by encoder ID.
/// Pipeline entries report draws, submitted vertices or indices times the
/// instance count, and draws for which the input count is unavailable.
///
/// The report ends with the time inside command buffers no encoder ran in, by
/// the kinds of the encoders on its two sides and by the pass that ended it.
///
/// Two limits of the measurement:
/// - A render pass's time is its footprint, from its first stage start to its
///   last stage end. On a tile-based GPU one pass's vertex work can overlap
///   the previous pass's fragment work, so footprints can add up to more than
///   the GPU-busy total.
/// - A pass with no draws may carry no valid samples. It is counted, with no
///   time.

#include <vitreo/common.hpp>

#include <memory>

namespace vitreo::graphics::gpu_profile {

inline constexpr char kPerCornerCullSuffix[] = "/cull-corner";

[[nodiscard]] bool enabled() noexcept;

/// The profiled encoders of one command buffer, owned by the recorder while
/// it records and handed to attach() when the buffer commits.
struct Recording;
struct RecordingDeleter {
    void operator()(Recording* recording) const noexcept;
};
using RecordingPtr = std::unique_ptr<Recording, RecordingDeleter>;

/// Create an encoder on @p command_buffer with timestamp samples attached.
/// @p queue is the recorder's id<MTLCommandQueue>. Each returns a +1 retained
/// encoder (take it with __bridge_transfer), or nullptr when sampling is
/// unavailable or this buffer's samples are used up; the caller then creates
/// its encoder the ordinary way and that pass goes unmeasured.
[[nodiscard]] void* begin_render(RecordingPtr& recording, void* queue,
                                 void* command_buffer,
                                 void* render_pass_descriptor);
void end_render(Recording* recording, void* encoder);
/// @p concurrent: the dispatch type the encoder has without the profile, so
/// that the profile measures the overlap the program gets.
[[nodiscard]] void* begin_compute(RecordingPtr& recording, void* queue,
                                  void* command_buffer, bool concurrent);
[[nodiscard]] void* begin_blit(RecordingPtr& recording, void* queue,
                               void* command_buffer);
void end_stage_work(Recording* recording) noexcept;
enum class ComputeDispatch : u8 { Ordered, Direct, Indirect };
/// Bracket one logical dispatch on an existing serial compute encoder.
/// Work is the replay group count for Ordered and one dispatch otherwise.
/// Returns -1 when explicit dispatch sampling is unavailable.
[[nodiscard]] long begin_dispatch(RecordingPtr& recording, void* queue,
                                  void* encoder, const char* label,
                                  ComputeDispatch kind, u64 work);
void end_dispatch(Recording* recording, void* encoder, long first);

/// The pipeline bound in the current pass changed to @p label.
void note_pipeline(Recording* recording, const char* label, bool render = false);
/// One draw, dispatch or blit operation in the current pass.
void note_work(Recording* recording) noexcept;
/// Render work. On draw-boundary devices the first nonempty draw starts the
/// timed span. Count zero leaves the span empty.
void note_draw(Recording* recording, void* encoder, u32 count,
               u64 input_elements = 0);

/// Resolve @p recording when @p command_buffer (not yet committed)
/// completes, and fold it into the report. Accepts a null recording.
void attach(void* command_buffer, RecordingPtr recording);

}  // namespace vitreo::graphics::gpu_profile
