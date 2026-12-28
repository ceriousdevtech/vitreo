// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
#include <string>
#include "graphics/metal/metal_gpu_profile.hpp"
#include "graphics/metal/metal_gpu_watch.hpp"
#include "graphics/metal/metal_timestamp_samples.hpp"
#include "graphics/contracts/gpu_access.hpp"
#include "graphics/metal/metal_pass_access.hpp"
#include <vitreo/common.hpp>

#include <array>
#include <memory>
#include <unordered_map>
#include <vector>

namespace vitreo::graphics {

class MetalResidentLog;    // metal_submit_queue.hpp
struct MetalResidentToken;

/// Records Metal commands into a command buffer.
/// All void* params are bridged Objective-C Metal objects.
class MetalCommandRecorder {
public:
    explicit MetalCommandRecorder(void* command_queue);  // id<MTLCommandQueue>
    ~MetalCommandRecorder();

    // -- Command buffer lifecycle ---
    void begin();
    /// Begin a command buffer only if one is not already open. Used by the
    /// device-level frame batcher so many render passes share one commit.
    void ensure_begun();
    /// Encode into @p retained_command_buffer (a +1 reference this recorder
    /// takes over), one already enqueued to hold its place on the queue.
    /// Only while no command buffer is open.
    void adopt_command_buffer(void* retained_command_buffer) noexcept {
        if (m_command_buffer == nullptr && retained_command_buffer != nullptr) {
            m_command_buffer = retained_command_buffer;
            ++m_command_buffer_serial;
        }
    }
    [[nodiscard]] bool has_command_buffer() const noexcept {
        return m_command_buffer != nullptr;
    }
    void* command_buffer() const { return m_command_buffer; }
    /// Identity within this recorder, including command buffers adopted by a lane.
    [[nodiscard]] u64 command_buffer_serial() const noexcept {
        return m_command_buffer != nullptr ? m_command_buffer_serial : 0u;
    }
    /// The command buffer with no encoder open on it, for a caller that
    /// encodes encoders of its own (MetalSubmitQueue::record_encode).
    void* command_buffer_for_encoders() {
        end_active_encoder();
        return m_command_buffer;
    }
    /// Recycle bump-allocated VS/PS constant slabs after a presented frame
    /// is committed. Mid-frame commits (encoder throttle, readback) must not
    /// call this: in-flight command buffers still read the current slot.
    void recycle_constant_slabs_after_present();

    // -- Render pass ---
    /// @p descriptor: MTLRenderPassDescriptor*.
    void begin_render_pass(void* descriptor, const MetalPassAccess& access = {});
    void end_render_pass();
    /// Count the samples that pass depth and stencil into the open pass's
    /// visibilityResultBuffer at @p offset (MTLVisibilityResultModeCounting).
    void set_visibility_counting(usize offset);

    // -- Render state ---
    /// @p pso: what a draw recorded as its pipeline, waited for when it is
    /// still compiling (metal_pipeline_state_of). False when there is no
    /// encoder or the compile failed: nothing may be drawn then.
    [[nodiscard]] bool set_render_pipeline(void* pso);
    /// Whether the open encoder has the pipeline of the draw encoded last.
    [[nodiscard]] bool has_render_pipeline() const noexcept {
        return m_render_pipeline_bound;
    }
    void set_depth_stencil(void* state);        // id<MTLDepthStencilState>

    /// True while a render pass is open. Callers must not record draw state
    /// when this is false: the encoder has been ended and released.
    [[nodiscard]] bool has_render_encoder() const noexcept {
        return m_render_encoder != nullptr;
    }
    /// The stride of a stream whose pipeline has it.
    static constexpr u32 kStaticStride = ~0u;
    /// @p stride: the bound pipeline takes this stream's stride from the
    /// binding (BackendPipelineDesc::dynamic_vertex_strides); 0 reads the
    /// element at @p offset for every vertex and instance.
    void set_vertex_buffer(void* buffer, usize offset, u32 index, u32 stride = kStaticStride);
    void set_fragment_buffer(void* buffer, usize offset, u32 index);
    /// Bind small per-draw constants inline, without a GPU buffer.
    void set_vertex_bytes(const void* data, usize length, u32 index);
    void set_fragment_bytes(const void* data, usize length, u32 index);
    void set_vertex_texture(void* texture, u32 index);
    void set_fragment_texture(void* texture, u32 index);
    void set_vertex_sampler(void* sampler, u32 index);
    /// Nothing in any texture or sampler slot of the two draw stages.
    void empty_texture_slots();
    void set_fragment_sampler(void* sampler, u32 index);

    // Viewport: {x, y, width, height, znear, zfar} as doubles
    void set_viewport(f64 x, f64 y, f64 w, f64 h, f64 znear, f64 zfar);
    void set_scissor(u32 x, u32 y, u32 w, u32 h);
    /// Whole viewport and scissor arrays (equal counts). Invalidates the
    /// single-viewport caches, since Metal's setViewport replaces the array.
    /// drawPatches over patches start..start+count-1 with the factor buffer
    /// bound; or, with @p indirect, over what it holds
    /// (MTLDrawPatchIndirectArguments).
    void draw_patches(void* factors, usize factors_offset, u32 control_points,
                      u32 patch_start, u32 patch_count, u32 instance_count,
                      u32 first_instance, void* indirect, usize indirect_offset);
    void set_viewports(const std::array<float, 6>* viewports,
                       const std::array<u32, 4>* scissors, u32 count);
    void set_cull_mode(u32 mode);       // MTLCullMode
    void set_triangle_fill_mode(u32 mode); // MTLTriangleFillMode
    void set_depth_clip_mode(u32 mode); // MTLDepthClipMode
    void set_depth_bias(f32 bias, f32 slope_scale, f32 clamp);
    void set_front_facing(u32 winding); // MTLWinding
    void set_blend_color(f32 r, f32 g, f32 b, f32 a);
    void set_stencil_reference(u32 ref);

    // -- Draw calls ---
    void draw(u32 primitive_type, u32 vertex_count, u32 start);
    void draw_indexed(u32 primitive_type, u32 index_count,
                      u32 index_type, void* index_buffer, usize offset);
    void draw_instanced(u32 primitive_type, u32 vertex_count,
                        u32 instance_count, u32 start_vertex, u32 start_instance);
    void draw_indexed_instanced(u32 primitive_type, u32 index_count,
                                u32 index_type, void* index_buffer, usize offset,
                                u32 instance_count, i32 base_vertex,
                                u32 start_instance);
    /// GPU-sourced draw. `args_buffer` holds MTLDrawPrimitivesIndirectArguments
    /// at `args_offset`, which is byte-identical to the layout D3D's
    /// DrawInstancedIndirect reads, so the guest buffer passes straight through.
    void draw_instanced_indirect(u32 primitive_type, void* args_buffer,
                                 usize args_offset);
    /// GPU-sourced indexed draw. `args_buffer` holds
    /// MTLDrawIndexedPrimitivesIndirectArguments at `args_offset`.
    /// @p count GPU-sourced draws, draw i reading its arguments at
    /// @p args_offset + i * @p stride; indexed or not. The caller keeps the
    /// buffers alive.
    void draw_indirect_run(bool indexed, u32 primitive_type, u32 index_type,
                           void* index_buffer, usize index_offset,
                           void* args_buffer, usize args_offset, usize stride,
                           u32 count);
    void draw_indexed_instanced_indirect(u32 primitive_type, u32 index_type,
                                         void* index_buffer, usize index_offset,
                                         void* args_buffer, usize args_offset);

    /// Mark resources reachable only through an argument buffer as resident.
    /// Metal makes a directly-bound resource resident implicitly; one reached
    /// through a descriptor table is not, and reading it without this either
    /// faults or returns nothing. @p resources may be null when @p count is 0.
    void use_render_resources(void* const* resources, u32 count,
                              bool read_only);
    void use_render_resources(const std::vector<void*>& resources,
                              bool read_only = false);

    /// Mesh-stage bindings (Metal keeps them apart from the vertex stage's,
    /// so a mesh draw neither reads nor disturbs the vertex binding caches).
    /// Uncached: each mesh draw binds what it reads.
    void set_mesh_buffer(void* buffer, usize offset, u32 index);
    void set_mesh_bytes(const void* data, usize length, u32 index);
    /// nullptr binds the black dummy, as set_vertex_texture does.
    void set_mesh_texture(void* texture, u32 index);
    void set_mesh_sampler(void* sampler, u32 index);
    void set_object_bytes(const void* data, usize length, u32 index);
    /// memoryBarrierWithScope:Buffers afterStages:Vertex
    /// beforeStages:Object|Mesh (Feature Set Tables fn 3: Apple3-10).
    void memory_barrier_vertex_to_mesh();
    /// memoryBarrierWithScope:Buffers afterStages:Vertex
    /// beforeStages:Vertex: an earlier draw's vertex-stage buffer writes
    /// (the cull index pass) before this draw's vertex stage, its index
    /// fetch included, reads them.
    void memory_barrier_vertex_to_vertex();
    /// Buffer writes of earlier object / mesh stages before this draw's
    /// object and mesh stages read them (device-staging chunks sharing a
    /// scratch; D3D12 view-instancing records).
    void memory_barrier_mesh_to_mesh();
    /// A fragment UAV or statistics write is visible to the next draw's
    /// vertex and fragment stages without ending the render pass. Ending
    /// the pass would load and store every attachment.
    ///
    /// The scope form waits for every texture, attachments included, so a
    /// tile that still holds the colour and depth targets has to store and
    /// reload them. Use it only when the written resources cannot be named.
    void memory_barrier_fragment_writes();
    /// The same ordering, for the named resources only. Attachments that
    /// are not in the list stay in tile memory.
    void memory_barrier_fragment_resources(void* const* resources, u32 count);
    void draw_mesh(u32 object_threadgroups, u32 threads_per_object,
                   u32 threads_per_mesh);
    /// D3D12 DispatchMesh: drawMeshThreadgroups with a 3-D grid and shapes,
    /// or its indirect form when `indirect` is set.
    void draw_mesh_grid(const std::array<u32, 3>& grid, const std::array<u32, 3>& object_shape,
                        const std::array<u32, 3>& mesh_shape, void* indirect, usize indirect_offset);
    void set_object_buffer(void* buffer, usize offset, u32 index);
    void use_compute_resources(const std::vector<void*>& resources,
                               u32 read_count = 0);
    /// A heap window's residency (MetalResidentToken): declares the log
    /// entries this encoder has not declared yet, once each, so a draw
    /// costs nothing once the encoder has seen its heap.
    void use_render_resident_log(const MetalResidentToken& token);
    void use_compute_resident_log(const MetalResidentToken& token);

    // -- Compute ---
    /// @p concurrent: MTLDispatchTypeConcurrent, whose dispatches the caller
    /// orders with memory_barrier_compute; otherwise serial.
    void begin_compute(bool concurrent = false);
    /// A compute encoder that does part of the vertex work of the render pass
    /// after it: it waits for what those vertex stages read, not for the
    /// compute work before it, and every later vertex stage waits for it.
    void begin_vertex_compute(const MetalPassAccess& access);
    void end_compute();
    [[nodiscard]] long begin_compute_profile(void* pso,
                                             gpu_profile::ComputeDispatch kind,
                                             u64 work);
    void end_compute_profile(long first);
    /// Complete prior dispatches and publish all buffer/texture side effects
    /// before another dispatch in the same concurrent compute encoder.
    void memory_barrier_compute();
    void set_compute_pipeline(void* pso);
    void set_compute_buffer(void* buffer, usize offset, u32 index);
    void set_compute_bytes(const void* data, usize length, u32 index);
    void set_compute_texture(void* texture, u32 index);
    void set_compute_sampler(void* sampler, u32 index);
    void dispatch(u32 gx, u32 gy, u32 gz, u32 tx, u32 ty, u32 tz);
    /// GPU-sourced dispatch. `args_buffer` holds three uint32 threadgroup
    /// counts at `args_offset` -- the layout D3D's DispatchIndirect reads.
    void dispatch_indirect(void* args_buffer, usize args_offset,
                           u32 tx, u32 ty, u32 tz);

    /// Encode a timeline signal or wait on the open command buffer. Both close
    /// the active encoder first: Metal orders an event against command-buffer
    /// boundaries, not against work inside an encoder.
    void signal_event(void* event, u64 value);
    void wait_for_event(void* event, u64 value);

    // -- Blit ---
    void blit_copy_buffer(void* src, usize src_off, void* dst, usize dst_off, usize size);
    void blit_fill_buffer(void* dst, usize offset, usize size, u8 value);
    void blit_copy_texture(void* src, void* dst, u32 width, u32 height);
    /// Shared staging buffer -> texture level/slice at (x, y, z). `options`
    /// is an MTLBlitOption: which plane of a depth+stencil texture it fills.
    void blit_copy_buffer_to_texture(void* src, usize bytes_per_row,
                                     usize bytes_per_image, u32 width,
                                     u32 height, u32 depth, void* dst,
                                     u32 level, u32 slice, u32 x, u32 y,
                                     u32 z, u32 options = 0,
                                     usize src_offset = 0);
    /// Texture level/slice box at (x, y, z) -> buffer. The inverse of
    /// blit_copy_buffer_to_texture: a byte copy, so it is also how two
    /// textures of different pixel formats exchange texels.
    void blit_copy_texture_to_buffer(void* src, u32 level, u32 slice, u32 x,
                                     u32 y, u32 z, u32 width, u32 height,
                                     u32 depth, void* dst,
                                     usize bytes_per_row,
                                     usize bytes_per_image,
                                     usize dst_offset = 0, u32 options = 0);
    /// Resolve an MSAA color texture into a single-sample texture of the
    /// same size and format. Closes any open render encoder first.
    void resolve_msaa_texture(void* src, void* dst, u32 src_level = 0,
                              u32 src_slice = 0, u32 dst_level = 0,
                              u32 dst_slice = 0);
    void blit_copy_texture_region(void* src, u32 src_x, u32 src_y, void* dst,
                                  u32 dst_x, u32 dst_y, u32 width, u32 height,
                                  u32 src_level = 0, u32 src_slice = 0,
                                  u32 dst_level = 0, u32 dst_slice = 0,
                                  u32 depth = 1, u32 src_z = 0,
                                  u32 dst_z = 0);
    void blit_generate_mipmaps(void* texture);

    // -- Submit ---
    void commit();
    /// Commit and return a retained command buffer (`id<MTLCommandBuffer>`).
    /// Caller owns the retain and must bridge-transfer it to release.
    [[nodiscard]] void* commit_retained();
    /// Commit after installing `on_complete(token)`. The callback runs on
    /// Metal's completion queue and must be thread-safe and non-blocking.
    void commit_with_handler(void (*on_complete)(u64), u64 token);
    /// Commit after installing `on_complete(context, gpu_end_seconds)`, where
    /// the time is the command buffer's GPUEndTime (host CACurrentMediaTime
    /// clock). Runs on Metal's completion queue; must not block.
    void commit_with_end_time(void (*on_complete)(void*, double),
                              void* context);
    void commit_and_wait();
    /// A timestamp query answered at the end of the latest encoder of the
    /// open command buffer, with no split (metal_timestamp_samples.hpp).
    /// False: the caller ends the pass and commits, as before.
    bool bind_timestamp(const std::shared_ptr<MetalTimestampCell>& cell);
    /// Whether a timestamp with work after it is still to come: only then do
    /// the encoders begun from now on sample their ends, and otherwise a
    /// timestamp takes the command buffer's.
    void expect_timestamps(bool expected) noexcept { m_expect_timestamps = expected; }
    /// The open command buffer runs work no timestamp sample bounds (an
    /// encoder made outside this recorder's begin paths).
    void note_unsampled_work();

    // -- Explicit ordering (GraphicsBackendDevice::ordering_barrier) ---
    /// A frontend whose descriptor tables leave hazards to it
    /// (BackendDescriptorTableDesc::explicit_ordering) ordered the work
    /// before this point against the work after it. From the first call on,
    /// every encoder of this recorder updates a fence of its own as it ends,
    /// and each encoder after a barrier waits, before its first stage, for
    /// the fences of every encoder between the two barriers before it (the
    /// encoders before those were waited for by them in turn). Directly
    /// bound resources keep Metal's own tracking.
    ///
    /// Call ordering_barrier_closes_open() first: true when an open render
    /// or compute encoder started after other encoders since the last
    /// barrier, so it cannot see their writes without ending first (it
    /// waited for nothing when it began). The caller ends it, then calls
    /// ordering_barrier().
    [[nodiscard]] bool ordering_barrier_closes_open() const noexcept;
    /// Instead of ending it: the open render encoder waits, from here on
    /// (Metal may hoist the wait to its start), for the fences of the
    /// encoders ordering_barrier_closes_open() named -- before the fragment
    /// stage only for a fragment-only barrier (VITREO_METAL_STAGE_FENCES).
    /// False when there is no such encoder or nothing to wait for. Call
    /// ordering_barrier() after it as usual.
    [[nodiscard]] bool ordering_wait_in_render(bool fragment_only);
    /// @p fragment_only: the barrier's consumers are fragment stages and
    /// copies (GraphicsBackendDevice::ordering_barrier_fragment). Render
    /// encoders after it wait for its fences before the fragment stage
    /// only; their vertex/object/mesh stages wait for the fences the last
    /// all-stage barrier named (m_vertex_wait_fences), which ordered every
    /// vertex-side consumer then. Compute and blit encoders wait for all.
    void ordering_barrier(bool fragment_only = false);
    /// GraphicsBackendDevice::stage_barrier (its kStage* bits): encoders after
    /// this wait, before the stages @p after, for the stages @p before of the
    /// encoders before it. An open render encoder waits itself and stays
    /// open; an open compute or blit encoder that would have to wait ends.
    /// From the first call on every encoder updates one fence per stage it
    /// has, fragment stages always run in encode order (attachment writes of
    /// a pass split across encoders), and so do compute and blit encoders
    /// (the steps of one backend operation).
    void stage_barrier(u32 before, u32 after);
    /// Whether stage_barrier orders the encoders.
    [[nodiscard]] bool stage_ordering() const noexcept { return m_stage_ordering; }
    /// The open render encoder goes on with another pass (or the encoder of
    /// begin_vertex_compute works for another one): its vertex side waits for
    /// @p access as well. Every fence it can name was updated by an encoder
    /// that ended before this one began, so the wait cannot deadlock.
    void add_vertex_access(const MetalPassAccess& access);
    /// What a GpuWriteMark keeps of the encoder opened last for @p stage
    /// (kFragmentStage, kComputeStage). 0 without stage_barrier ordering.
    static constexpr usize kFragmentStage = 1, kComputeStage = 2;
    [[nodiscard]] u64 position(usize stage) const noexcept {
        return m_stage_ordering ? m_position_base | m_stage_sequence[stage] : 0;
    }
    /// @p position in this recorder's own order; 0 for another recorder's,
    /// which only events order against this one.
    [[nodiscard]] u64 sequence_of(u64 position) const noexcept {
        constexpr unsigned shift = GpuWriteMark::kQueueShift;
        return (position >> shift) == (m_position_base >> shift) ? position & ((u64{1} << shift) - 1) : 0;
    }
    /// While set, compute and blit work writes only what carries its position
    /// (GpuWriteMark). Otherwise every later vertex stage waits for it.
    void set_writes_marked(bool marked) noexcept { m_writes_marked = marked; }
    /// Whether a barrier inside the open render encoder ordered vertex stages
    /// after fragment stages.
    [[nodiscard]] bool vertex_barrier_in_pass() const noexcept { return m_vertex_barrier_in_pass; }
    /// Tests: per stage, the last position complete before the vertex side of
    /// the encoder opened last for it could run.
    [[nodiscard]] const std::array<u64, 3>& last_vertex_covers() const noexcept { return m_last_vertex_covers; }
    [[nodiscard]] bool has_open_compute() const noexcept {
        return m_compute_encoder != nullptr;
    }
    /// Encoders the recorder does not open itself (command_buffer_for_
    /// encoders): everything before them completes first, and everything
    /// after them waits for them (an event wait on the command buffer).
    void ordering_full_barrier();

    // -- Debug markers (D3D event markers, GraphicsBackendDevice) ---
    /// Open a named group. Metal balances debug groups per encoder, while a
    /// D3D event spans any number of passes: the open groups are pushed onto
    /// every encoder as it begins and popped before it ends, so each encoder
    /// shows the events it lies in.
    void push_debug_group(const std::string& label);
    /// Close the innermost open group; with none open (an unbalanced
    /// EndEvent), nothing happens.
    void pop_debug_group();
    /// A named point: a signpost in the open encoder, or an empty group
    /// between encoders.
    void insert_debug_signpost(const std::string& label);

    MetalCommandRecorder(const MetalCommandRecorder&) = delete;
    MetalCommandRecorder& operator=(const MetalCommandRecorder&) = delete;

private:
    [[nodiscard]] void* active_encoder() const noexcept {
        return m_render_encoder != nullptr    ? m_render_encoder
               : m_compute_encoder != nullptr ? m_compute_encoder
                                              : m_blit_encoder;
    }
    /// Push every open debug group onto a just-created @p encoder.
    void open_debug_groups(void* encoder);
    /// Pop what open_debug_groups and push_debug_group put on @p encoder,
    /// before it ends.
    void close_debug_groups(void* encoder);
    void end_active_encoder();
    void ensure_blit_encoder();
    void note_blit(const char* what, usize bytes);
    void reset_render_state_cache();
    void advance_inline_constant_frame();
    void release_constant_slabs();
    void bind_large_constants(bool vertex, const void* data, usize length,
                              u32 index);
    [[nodiscard]] void* disabled_depth_stencil();
    [[nodiscard]] void* dummy_black_texture();
    [[nodiscard]] void* default_sampler();

    void* m_queue = nullptr;
    void* m_command_buffer = nullptr;
    u64 m_command_buffer_serial = 0;
    /// What the current command buffer holds, for gpu_watch (pipeline labels
    /// in encode order, render passes).
    gpu_watch::Summary m_cb_summary;
    std::vector<gpu_watch::EventWait> m_cb_waits;
    /// VITREO_GPU_PROFILE: this command buffer's timestamped encoders.
    gpu_profile::RecordingPtr m_profile;
    /// This command buffer's end-of-encoder timestamp samples, and how many
    /// encoders it has begun (metal_timestamp_samples.hpp).
    timestamp_samples::BatchPtr m_ts;
    bool m_expect_timestamps{true};
    /// Whether the next encoder samples its end.
    [[nodiscard]] bool samples_encoder();
    u32 m_cb_encoders{0};
    /// The sampled encoder for a new render / compute / blit encoder, or nil.
    void* timestamp_render_encoder(void* descriptor);
    void* timestamp_compute_encoder(bool concurrent);
    void* timestamp_blit_encoder();
    void attach_timestamps(void* command_buffer);
    void* m_render_encoder = nullptr;
    /// Resources already declared on m_render_encoder, and the usage bits
    /// given to useResource. Argument-buffer residency is per encoder, not
    /// per draw: repeating it for every draw is a host call and a GPU hazard
    /// update. Cleared with the render-state cache when the encoder ends.
    void* m_resource_encoder = nullptr;
    /// What useResources: is given, unretained: the list being encoded holds
    /// it. Scratch of one call.
    std::vector<void*> m_fresh_resources;
    /// What this compute encoder was told of (use_compute_resources), each
    /// at the place its address gives; one that lost its place is told of
    /// again, which Metal allows.
    struct ComputeUse {
        void* resource{nullptr};
        u32 encoder{0};  ///< m_compute_encoder_serial
        u32 usage{0};
    };
    std::array<ComputeUse, 512> m_compute_uses{};
    u32 m_compute_encoder_serial{0};
    std::unordered_map<void*, unsigned> m_resource_usage;
    /// Last use_render_resources list on this encoder. Grass and other
    /// repeated draws name the same resources; the map lookup is the cost.
    std::vector<void*> m_last_use;
    unsigned m_last_use_need{0};
    bool m_last_use_valid{false};
    /// use_*_resident_log: per open encoder, how many entries of each log
    /// it has declared. The log is held so its address cannot be reused by
    /// a newer one while this encoder is open.
    struct DeclaredLog {
        std::shared_ptr<MetalResidentLog> log;
        u32 count{0};
        bool writable{false};
    };
    void* m_log_encoder = nullptr;
    std::unordered_map<const MetalResidentLog*, DeclaredLog> m_declared_logs;
    std::vector<void*> m_log_scratch;
    void use_resident_log(const MetalResidentToken& token, void* encoder,
                          bool render);
    void* m_compute_encoder = nullptr;
    void* m_blit_encoder = nullptr;
    /// ordering_barrier: on once a frontend asked for explicit ordering.
    bool m_ordering{false};
    /// The open encoder's fence (taken as it begins), the fences of the
    /// encoders ended since the last barrier, the fences each encoder now
    /// waits for, and fences free for reuse. MTLFence: a wait sees the last
    /// update encoded before it, so a fence is reused only once nothing
    /// will wait for its old update.
    void* m_open_fence{nullptr};
    bool m_open_fence_sealed{false};
    std::vector<void*> m_group_fences;
    std::vector<void*> m_wait_fences;
    /// What a render encoder's vertex-side stages wait for: m_wait_fences
    /// after an all-stage barrier, kept through fragment-only ones.
    std::vector<void*> m_vertex_wait_fences;
    /// The last barrier was fragment-only: m_wait_fences are waited before
    /// the fragment stage only.
    bool m_wait_fragment_only{false};
    /// Free fences no wait set still names.
    void release_fences(std::vector<void*>& fences);
    std::vector<void*> m_free_fences;
    /// stage_barrier. Stage 0 vertex, 1 fragment, 2 compute and blit.
    static constexpr usize kStageCount = 3;
    struct StageFence {
        void* fence{nullptr};
        usize stage{0};
        u64 sequence{0};  ///< position among the encoders with this stage
        /// Per stage, the last position complete before this fence's stage
        /// ran: whoever waits for this fence waits for those too.
        std::array<u64, kStageCount> covers{};
    };
    using StageFences = std::vector<std::shared_ptr<StageFence>>;
    [[nodiscard]] std::shared_ptr<StageFence> take_stage_fence(usize stage);
    /// Encode, on the open encoder, the waits stage @p stage still needs.
    /// @p whole: the list names every vertex stage up to its last one.
    void encode_stage_waits(void* encoder, int kind, usize stage, const StageFences& wanted, bool whole = true);
    /// The same for its vertex side: one pass of the encoder.
    void encode_vertex_waits(void* encoder, int kind, const MetalPassAccess& access);
    /// The open render encoder writes as @p access says. Its fragment stage
    /// stands for its vertex stage too, which runs before it.
    void note_pass_writes(const MetalPassAccess& access) noexcept {
        if (!access.writes_marked) m_stage_unknown[kFragmentStage] = m_stage_open[kFragmentStage]->sequence;
    }
    /// The open compute or blit encoder writes something.
    void note_compute_writes() noexcept {
        if (m_stage_open[kComputeStage] && !m_writes_marked) {
            m_stage_unknown[kComputeStage] = m_stage_open[kComputeStage]->sequence;
        }
    }
    /// The fence to wait for so that position @p need of @p stage is complete
    /// (those stages run in order); null when nothing is left to wait for.
    [[nodiscard]] std::shared_ptr<StageFence> recent_fence(usize stage, u64 need) const;
    void open_compute_encoder(bool concurrent, const MetalPassAccess* vertex);
    /// Drop the fences another one in the list covers, and repeats.
    static void prune_stage_fences(StageFences& fences);
    bool m_stage_ordering{false};
    std::array<u64, kStageCount> m_stage_sequence{};
    std::array<std::shared_ptr<StageFence>, kStageCount> m_stage_open;
    std::array<StageFences, kStageCount> m_stage_done, m_stage_wait;
    /// The newest fences of the fragment and compute stages, in order, for
    /// vertex stages that wait for one position (kRecentFences each).
    static constexpr usize kRecentFences = 128;
    std::array<StageFences, kStageCount> m_stage_recent;
    /// Positions complete whatever the fences say (ordering_full_barrier).
    std::array<u64, kStageCount> m_stage_complete{};
    /// The last positions whose writes carry no mark: every vertex stage
    /// waits for them.
    std::array<u64, kStageCount> m_stage_unknown{};
    /// The last encoder of begin_vertex_compute; each waits for the one before.
    std::shared_ptr<StageFence> m_vertex_compute;
    /// This recorder's number, above GpuWriteMark::kQueueShift.
    u64 m_position_base{0};
    bool m_writes_marked{false};
    /// The open encoder's vertex side has waited for what it reads, whatever
    /// barriers follow.
    bool m_open_exact{false};
    bool m_vertex_barrier_in_pass{false};
    std::array<u64, 3> m_last_vertex_covers{};
    StageFences m_stage_earlier;  ///< stage_barrier's list, empty between calls
    void* m_order_event{nullptr};  ///< id<MTLEvent>, ordering_full_barrier
    u64 m_order_event_value{0};
    /// An encoder just began: wait for m_wait_fences and take a fence.
    /// @p vertex: what its vertex side waits for; on a compute encoder, that
    /// it has no other side (begin_vertex_compute).
    void ordering_encoder_began(void* encoder, int kind, const MetalPassAccess* vertex = nullptr);
    /// The open encoder is about to end: update its fence.
    void ordering_encoder_ending(void* encoder, int kind);
    [[nodiscard]] void* take_fence();
    /// The open debug groups, outermost first, and how many of them the
    /// active encoder carries.
    std::vector<std::string> m_debug_groups;
    usize m_encoder_debug_depth = 0;
    /// Groups pushed past kMaxDebugGroups (an application that never ends
    /// its events): counted, so their pops still pair, but not mirrored onto
    /// every encoder.
    static constexpr usize kMaxDebugGroups = 64;
    usize m_debug_overflow = 0;
    /// Always/no-write depth-stencil. AMDMTLBronzeDriver SIGSEGVs when
    /// setDepthStencilState: is passed nil (fault at 0x18); Apple GPUs
    /// treat nil as the default. Draws with no depth attachment must bind
    /// this instead.
    void* m_disabled_depth_stencil = nullptr;
    /// 1x1 transparent-black and a clamp/linear sampler. Binding nil
    /// textures/samplers is defined as black on Apple GPUs; AMD Polaris
    /// samples garbage (park geometry/lightmaps flicker).
    void* m_dummy_black_texture = nullptr;
    void* m_default_sampler = nullptr;

    void* m_render_pipeline = nullptr;
    void* m_depth_stencil = nullptr;
    std::array<f64, 6> m_viewport{};
    std::array<u32, 4> m_scissor{};
    u32 m_cull_mode{0};
    u32 m_triangle_fill_mode{0};
    u32 m_depth_clip_mode{0};
    std::array<f32, 3> m_depth_bias{};
    u32 m_front_facing{0};
    static constexpr u32 kCachedBufferSlots = 32;
    static constexpr u32 kCachedTextureSlots = 16;
    std::array<void*, kCachedBufferSlots> m_vertex_buffers{};
    std::array<usize, kCachedBufferSlots> m_vertex_buffer_offsets{};
    std::array<bool, kCachedBufferSlots> m_vertex_buffer_bound{};
    std::array<u32, kCachedBufferSlots> m_vertex_buffer_strides{};
    std::array<void*, kCachedBufferSlots> m_fragment_buffers{};
    std::array<usize, kCachedBufferSlots> m_fragment_buffer_offsets{};
    std::array<bool, kCachedBufferSlots> m_fragment_buffer_bound{};
    std::array<void*, kCachedTextureSlots> m_vertex_textures{};
    std::array<bool, kCachedTextureSlots> m_vertex_texture_bound{};
    std::array<void*, kCachedTextureSlots> m_vertex_samplers{};
    std::array<bool, kCachedTextureSlots> m_vertex_sampler_bound{};
    /// Every texture and sampler slot has the stand-in for "nothing bound".
    bool m_texture_slots_empty{false};
    std::array<void*, kCachedTextureSlots> m_fragment_textures{};
    std::array<bool, kCachedTextureSlots> m_fragment_texture_bound{};
    std::array<void*, kCachedTextureSlots> m_fragment_samplers{};
    std::array<bool, kCachedTextureSlots> m_fragment_sampler_bound{};
    /// The inline constant bytes last bound at index 0, kept to skip a
    /// rebind of identical bytes (a memcmp; a byte-serial hash of up to 4 KiB
    /// per draw was ~20% of the encode thread).
    std::vector<u8> m_vs_bytes_last;
    bool m_vs_bytes_bound{false};
    std::vector<u8> m_ps_bytes_last;
    bool m_ps_bytes_bound{false};
    /// Per-draw constant payloads larger than Metal's 4 KiB set*Bytes copy.
    /// One reused buffer is unsafe: later draws overwrite in-flight GPU reads
    /// (more objects → more stomps → worse geometry at high detail).
    struct ConstantSlab {
        void* buffer{nullptr};
        usize capacity{0};
        usize used{0};
    };
    static constexpr u32 kConstantFrames = 3;
    std::array<std::vector<ConstantSlab>, kConstantFrames> m_vs_constant_slabs;
    std::array<std::vector<ConstantSlab>, kConstantFrames> m_ps_constant_slabs;
    u32 m_constant_frame{0};
    /// GPU generation the slabs of each constant frame were last written for.
    /// Recycling used to key off a 3-Present ring, which is a proxy for "the
    /// GPU is done" and fails whenever the CPU runs more than kConstantFrames
    /// ahead. One guest presents at ~2400 fps, so it wraps continuously and
    /// overwrites constants under draws still in flight. MetalBuffer moved its
    /// discard pool off exactly this heuristic (see g_slot_gen); this is the
    /// same fix for the constant pool.
    std::array<u64, kConstantFrames> m_constant_slot_gen{};
    u32 m_vs_constant_slab{0};
    u32 m_ps_constant_slab{0};
    bool m_render_pipeline_bound{false};
    bool m_depth_stencil_bound{false};
    bool m_viewport_bound{false};
    bool m_scissor_bound{false};
    bool m_cull_mode_bound{false};
    bool m_triangle_fill_mode_bound{false};
    bool m_depth_clip_mode_bound{false};
    bool m_depth_bias_bound{false};
    bool m_front_facing_bound{false};
};

} // namespace vitreo::graphics
