// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_submit_queue.hpp
/// @brief Command stream: guest records, a worker encodes Metal.

#include <vitreo/common.hpp>
#include <vitreo/wait_trace.hpp>
#include "graphics/contracts/backend_device.hpp"
#include "graphics/metal/block_recycler.hpp"
#include "graphics/metal/metal_pass_access.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <functional>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::graphics {

class MetalBackendBuffer;
class MetalBackendTextureBuffer;
struct MetalRelocatedTable;
class MetalCommandRecorder;
class MetalFramePacer;
class MetalSwapchain;
class MetalTexture;
struct MetalTileMappingBatch;

/// One resolved draw's plain state: every CsDraw field but the vectors, so a
/// draw can be reset by assignment and compared field by field (the delta
/// record, delta_record.hpp). Handles are `id<MTL*>`.
/// Everything a persistent descriptor table (a D3D12 shader-visible heap,
/// BackendDescriptorTableDesc::persistent) has reached since this log began:
/// retained `id<MTLResource>` handles, appended only, each once. A draw
/// carries a MetalResidentToken -- this log and its length when the draw was
/// recorded -- instead of one handle per slot, and the encoder declares only
/// the entries its encoder has not seen yet (MetalCommandRecorder::
/// use_resident_log), so a draw costs O(1) however large the heap is.
/// A handle a slot no longer names stays until the table starts a new log,
/// which it does once such entries outnumber the live ones.
class MetalResidentLog {
public:
    MetalResidentLog() = default;
    MetalResidentLog(const MetalResidentLog&) = delete;
    MetalResidentLog& operator=(const MetalResidentLog&) = delete;
    /// Releases every handle (metal_submit_queue_ownership.mm).
    ~MetalResidentLog();
    /// Takes over one reference of @p retained.
    void append(void* retained) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_handles.push_back(retained);
    }
    [[nodiscard]] u32 size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<u32>(m_handles.size());
    }
    /// Entries [from, to) appended to @p out.
    void read(u32 from, u32 to, std::vector<void*>& out) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        to = std::min<u32>(to, static_cast<u32>(m_handles.size()));
        for (u32 i = from; i < to; ++i) out.push_back(m_handles[i]);
    }

private:
    mutable std::mutex m_mutex;
    std::vector<void*> m_handles;
};

/// Bytes [begin, end) of an MTLBuffer a draw may write.
struct BufferWriteRange {
    void* buffer{nullptr};
    u64 begin{0};
    u64 end{~u64{0}};
    friend bool operator==(const BufferWriteRange&, const BufferWriteRange&) = default;
};
static_assert(sizeof(BufferWriteRange) == 24);

/// A draw's or dispatch's view of a MetalResidentLog: its first `count`
/// entries, declared read-only unless `writable`.
struct MetalResidentToken {
    std::shared_ptr<MetalResidentLog> log;
    u32 count{0};
    bool writable{false};
};

/// CsDrawState::vertex_slots: a buffer index, and for a pipeline that takes its
/// strides from the binding (BackendPipelineDesc::dynamic_vertex_strides) the
/// flag and the stride.
inline constexpr u32 kVertexSlotIndexMask = 0x7Fu;
inline constexpr u32 kVertexSlotDynamicStride = 0x80u;
inline constexpr u32 kVertexSlotStrideShift = 8u;

struct CsDrawState {
    bool indirect_resources_read_only{false};
    /// BackendDrawCall::resources_in_tables: of vs_cbuffer / ps_cbuffer only
    /// the dynamic-offset buffer's entry is used, and no texture or sampler.
    bool resources_in_tables{false};
    /// BackendDrawCall::binds_textures and binds_samplers are both false: no
    /// entry of `textures`, `samplers` or their vertex twins is set.
    bool texture_slots_empty{false};
    /// `textures` from this index up are u# registers, which the draw writes;
    /// below it they are only read. 16 for a draw whose s8..s15 are bound
    /// (BackendDrawCall::upper_fragment_textures).
    u8 uav_texture_base{graphics::BACKEND_UAV_TEXTURE_BASE};
    void* pipeline{nullptr};
    void* depth_stencil{nullptr};
    u32 stencil_reference{0};
    /// The draw can write the depth or stencil attachment (depth writes on,
    /// or a stencil test with a non-zero write mask). Conservative.
    bool writes_depth_stencil{true};
    /// The two planes of writes_depth_stencil, separately: the draw can
    /// write the depth plane (depth writes on) / the stencil plane (a
    /// stencil test with a non-zero write mask and an operation other than
    /// Keep). A sample of the attached depth-stencil texture reads one plane
    /// (a depth view or a stencil view), and only a write to THAT plane
    /// makes the tile differ from the texel it reads. Conservative defaults.
    bool writes_depth{true};
    bool writes_stencil{true};
    /// The draw can write a colour attachment. False when the pixel shader
    /// is off or every render-target write mask is zero. A colour sample
    /// needs an encoder boundary only after one of these.
    bool writes_color{true};
    std::array<void*, 16> vertex_buffers{};
    std::array<usize, 16> vertex_offsets{};
    /// Metal's buffer index, with kVertexSlotDynamicStride the draw's stride
    /// above it.
    std::array<u32, 16> vertex_slots{};
    u32 vertex_stream_count{0};
    void* index_buffer{nullptr};
    usize index_offset{0};
    u32 index_type{0};
    bool indexed{false};
    /// push-intern (graphics/contracts/slim_record.hpp): the push blocks as
    /// spans instead of the two vectors. While `push_pending` they are the
    /// CALLER's bytes, valid only until record_draw returns; record_draw then
    /// points them at the recording's PushArena (a block equal to the stage's
    /// previous one shares its copy), or copies them into vs_const / ps_const
    /// when the draw goes where the arena does not (a captured command list,
    /// the shared-resource path) or a block is larger than an arena chunk.
    /// The encoder binds these when set, else the vectors.
    const u8* vs_push{nullptr};
    const u8* ps_push{nullptr};
    u32 vs_push_size{0};
    u32 ps_push_size{0};
    bool push_pending{false};
    std::array<void*, 16> vs_cbuffer{};
    std::array<usize, 16> vs_cbuffer_off{};
    std::array<void*, 16> ps_cbuffer{};
    std::array<usize, 16> ps_cbuffer_off{};
    std::array<void*, 16> textures{};
    std::array<void*, 16> samplers{};
    std::array<void*, 16> vertex_textures{};
    std::array<void*, 16> vertex_samplers{};
    std::array<float, 6> viewport{};
    std::array<float, 4> blend_color{1.0f, 1.0f, 1.0f, 1.0f};
    u32 scissor_x{0};
    u32 scissor_y{0};
    u32 scissor_w{0};
    u32 scissor_h{0};
    bool scissor{false};
    u32 cull_mode{0};
    u32 fill_mode{0};
    u32 depth_clip_mode{0};
    float depth_bias{0.0f};
    float depth_bias_slope_scale{0.0f};
    float depth_bias_clamp{0.0f};
    u32 winding{0};
    u32 primitive{0};
    u32 vertex_count{0};
    u32 index_count{0};
    u32 instance_count{1};
    u32 first_vertex{0};
    u32 first_instance{0};
    i32 base_vertex{0};
    /// Non-null for a GPU-sourced draw: the counts above are unused and Metal
    /// reads the argument block from this buffer at indirect_offset.
    void* indirect_args{nullptr};
    usize indirect_offset{0};
    /// Non-null for a patch draw (drawPatches) through a tessellation
    /// pipeline; the counts above are unused.
    void* tess_factors{nullptr};
    usize tess_factors_offset{0};
    u32 patch_start{0};
    u32 patch_count{0};
    u32 patch_control_points{0};
    /// Fragment-stage u# buffer UAVs, bound at BACKEND_UAV_BUFFER_BASE + slot.
    /// Texture UAVs need no array of their own: `textures` is indexed by Metal
    /// texture index, so a u# texture is placed straight at
    /// BACKEND_UAV_TEXTURE_BASE + slot.
    std::array<void*, 8> ps_uav_buffer{};
    std::array<usize, 8> ps_uav_buffer_off{};
    /// Fragment-stage UAV counters, bound at BACKEND_UAV_COUNTER_BUFFER_BASE + k.
    std::array<void*, graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS> ps_uav_counter{};
    std::array<usize, graphics::BACKEND_MAX_UAV_COUNTER_BINDINGS>
        ps_uav_counter_off{};
    /// Fragment-stage PIPELINE_STATISTICS record, bound at
    /// BACKEND_FRAGMENT_STATISTICS_BUFFER_INDEX.
    void* ps_statistics{nullptr};
    usize ps_statistics_off{0};
    /// Descriptor-table argument buffers per stage, indexed by descriptor set,
    /// bound at BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set. When any is set the
    /// flat bindings above are unused for that stage.
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> vs_descriptor_tables{};
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> ps_descriptor_tables{};
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> vs_descriptor_offsets{};
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> ps_descriptor_offsets{};
    /// A mesh draw (BackendMeshDraw): non-zero object threadgroups. Its
    /// vertex-stage bindings above are bound on the mesh stage. Full records
    /// only (record_backend_draw keeps mesh draws off the delta path).
    u32 mesh_object_groups{0};
    u32 mesh_groups{0};
    u32 mesh_object_threads{0};
    u32 mesh_threads{0};
    bool barrier_before_mesh{false};
    /// BackendDrawCall::barrier_before_vertex. Full records only
    /// (record_backend_draw keeps such draws off the delta path).
    bool barrier_before_vertex{false};
    bool indirect_index_span_proven{false};
    /// A D3D12 DispatchMesh (BackendMeshDraw::d3d12_dispatch): the grid, or
    /// the indirect arguments, and both threadgroup shapes. The object
    /// stage's tables (os_descriptor_tables) and push block (os_const).
    std::array<u32, 3> mesh_grid{};
    std::array<u32, 3> mesh_object_shape{1, 1, 1};
    std::array<u32, 3> mesh_shape{1, 1, 1};
    void* mesh_indirect{nullptr};
    usize mesh_indirect_offset{0};
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> os_descriptor_tables{};
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> os_descriptor_offsets{};
    void* mesh_statistics{nullptr};
    usize mesh_statistics_offset{0};
    /// BackendMeshDraw::scratch / group_origin / serialize.
    void* mesh_scratch{nullptr};
    usize mesh_scratch_offset{0};
    std::array<u32, 4> mesh_origin{};
    bool mesh_serialize{false};
    /// BackendMeshDraw::origin_buffer / capture (raster capture).
    void* mesh_origin_buffer{nullptr};
    usize mesh_origin_buffer_offset{0};
    void* mesh_capture{nullptr};
    usize mesh_capture_offset{0};
    /// BackendMeshDraw::object_capture / mesh_capture (view-instancing
    /// records, kMeshViewCaptureBufferIndex).
    void* object_view_capture{nullptr};
    usize object_view_capture_offset{0};
    void* mesh_view_capture{nullptr};
    usize mesh_view_capture_offset{0};
    [[nodiscard]] bool d3d12_mesh() const {
        return mesh_object_groups == 0 && (mesh_grid[0] != 0 || mesh_indirect != nullptr);
    }
};

/// One resolved draw. Handles are retained `id<MTL*>` until the worker
/// finishes the list that contains them. Uniform bytes are copied.
/// A relocated list's draws share native resource ownership. The recording
/// thread populates it first, then the serialized splice thread adds late
/// bindings. Encoding only holds the token; it never mutates this set.
class MetalDrawResources {
public:
    MetalDrawResources() = default;
    MetalDrawResources(const MetalDrawResources&) = delete;
    MetalDrawResources& operator=(const MetalDrawResources&) = delete;
    ~MetalDrawResources();
    /// One writer at a time: the capturing thread while it records, then
    /// whichever thread applies a splice of the list (splice_apply), which
    /// holds mutex() -- two spliced ranges of one list may be applied on two
    /// encode lanes at once.
    void retain(void* handle);
    /// Takes over a reference the caller holds on @p handle.
    void adopt(void* handle);
    [[nodiscard]] std::mutex& mutex() noexcept { return m_mu; }
private:
    /// One reference each. A handle may be here more than once: only its
    /// recent uses are looked for, since a list's draws name the same few
    /// handles again and again.
    std::vector<void*> m_handles;
    std::array<void*, 256> m_recent{};
    std::mutex m_mu;
};

struct CsDraw : CsDrawState {
    /// Lossless run length of identical consecutive relocated draws. Every
    /// repetition is encoded through the ordinary draw ordering path.
    u32 repetitions{1};
    /// A run of GPU-sourced draws (DrawIndexedInstancedIndirect called for
    /// consecutive argument records): repetition i reads its arguments at
    /// indirect_offset + i * indirect_stride. 0: every repetition is the
    /// same draw.
    u32 indirect_stride{0};
    /// Null for ordinary draws, which own each handle separately. Captured
    /// draws keep every resource alive through this shared token instead.
    std::shared_ptr<MetalDrawResources> resources;
    /// The stages' push blocks, one fixed size (PushConstants), copied for
    /// every draw: allocated here and freed by the encode thread, so their
    /// storage is recycled (block_recycler.hpp).
    using PushBytes = std::vector<u8, RecyclingAllocator<u8, 256>>;
    PushBytes vs_const;
    PushBytes ps_const;
    PushBytes os_const;  ///< D3D12 mesh: the object stage's push block
    /// A viewport array (BackendDrawCall::viewports): all 16 slots, disabled
    /// ones already turned into empty scissor rects. Empty for the ordinary
    /// single-viewport draw, which uses the fields above.
    std::vector<std::array<float, 6>> viewports;
    std::vector<std::array<u32, 4>> scissors;
    /// Resources reachable only through the descriptor tables (and typed
    /// buffers' storage). An argument buffer does not make what it points at
    /// resident, so the encoder has to be told.
    ///
    /// The first `resident_read_count` handles are shader-resource and
    /// constant-buffer views: D3D defines those as read-only. The rest are
    /// unordered-access views and are declared writable. Zero means the
    /// split is unknown and the draw-level certificate decides.
    std::vector<void*> resident;
    /// Relocated draws with identical resolved residency share the immutable
    /// array. Their resource token owns the native handles, independently.
    std::shared_ptr<const std::vector<void*>> shared_resident;
    [[nodiscard]] std::span<void* const> residency() const noexcept {
        return shared_resident ? std::span<void* const>(*shared_resident)
                               : std::span<void* const>(resident);
    }
    u32 resident_read_count{0};
    /// What persistent descriptor tables (D3D12 heap windows) reach, one
    /// token per table. Full records only: a draw that binds one is never
    /// delta-recorded.
    std::vector<MetalResidentToken> resident_logs;
    /// The byte ranges the written half of `resident` can be written in,
    /// while `write_ranges_known`: what each written descriptor table's
    /// buffer slots bind, [offset, offset + view length) of the MTLBuffer
    /// (to its end where the length is unknown). A D3D12 buffer is a window
    /// of its heap's MTLBuffer, so the handle alone names the whole heap.
    /// Not known (a relocated draw), every written resident buffer counts as
    /// written whole. Index-clamp staleness only (draw_may_write_range).
    std::vector<BufferWriteRange> write_ranges;
    /// Empty where barriers order the writes
    /// (BackendDrawCall::writes_ordered_by_barriers).
    bool write_ranges_known{false};
};

/// A hash of everything @p draw makes the encoder bind and draw: every
/// handle, offset and value, and the push blocks by their bytes (wherever
/// they are kept). Two draws with equal hashes encode alike. For the delta
/// record's verify mode and its golden tests.
[[nodiscard]] u64 cs_draw_state_hash(const CsDraw& draw);

struct CsBeginPass {
    /// Relocated captures share native attachment ownership with their arena.
    /// Visibility passes retain separately because reopening replaces storage.
    std::shared_ptr<MetalDrawResources> resources;
    std::array<void*, 8> colors{};
    u32 color_count{0};
    void* depth{nullptr};
    u32 depth_level{0};
    u32 depth_slice{0};
    void* resolve{nullptr};
    bool preserve{true};
    bool clear_color{false};
    std::array<float, 4> color_clear{};
    /// Per-attachment clears, independent of `clear_color` (which clears every
    /// attachment to one colour): bit i clears colors[i] to color_clears[i] on
    /// load. Set by record_begin_pass when it folds the clear-only passes
    /// recorded just before this one into it (fold_trailing_clears_locked).
    u8 color_clear_mask{0};
    std::array<std::array<float, 4>, 8> color_clears{};
    bool clear_depth{false};
    bool clear_stencil{false};
    float depth_clear{1.0f};
    std::array<u32, 8> color_levels{};
    std::array<u32, 8> color_slices{};
    /// MTLRenderPassAttachmentDescriptor.depthPlane -- the W slice of a 3D
    /// texture attachment. Zero for every 2D attachment.
    std::array<u32, 8> color_depth_planes{};
    u32 render_target_array_length{1};
    bool stencil{false};
    u8 stencil_clear{0};
    /// Attachment-less pass (no colours, no depth): the rasterizer's extent
    /// and sample count (MTLRenderPassDescriptor.renderTargetWidth/Height,
    /// defaultRasterSampleCount). Zero width means a normal pass.
    u32 default_width{0};
    u32 default_height{0};
    u32 default_samples{1};
    /// BackendRenderPassDesc::center_sample_positions: every sample of the
    /// multisampled attachments at (0.5, 0.5).
    bool center_samples{false};
    /// Occlusion counting (GpuOcclusionCounter): the pass's
    /// visibilityResultBuffer (an id<MTLBuffer>, retained with the op) and
    /// the offset its draws count samples into, in
    /// MTLVisibilityResultModeCounting. `visibility_accumulate` selects
    /// MTLVisibilityResultTypeAccumulate (macOS 26): the pass adds to the
    /// value already at the offset instead of replacing it.
    void* visibility_buffer{nullptr};
    usize visibility_offset{0};
    bool visibility_accumulate{false};
    /// plan_depth_free: no draw of this pass can read or write depth or
    /// stencil (each pipeline has a depth-free twin), so the encoder leaves
    /// the depth-stencil attachment off and the tile never loads or stores
    /// it. Set per list by the planner, copied with the descriptor.
    bool depth_free{false};
    /// A discard marker, not a pass (BackendTexture2D::discard_subresource,
    /// D3D12 DiscardResource): its one attachment's contents become
    /// undefined. It is never encoded. plan_store_elision drops the store of
    /// the pass before it that left that view and turns the load of the
    /// next pass attaching it into DontCare, when nothing names the texture
    /// in between. For a depth marker, `depth_load_discard` /
    /// `stencil_load_discard` say which planes it discards.
    bool discard_only{false};
    /// Set per list by plan_store_elision on a pass whose attachment a
    /// discard marker reached: bit i loads colors[i] DontCare; the depth or
    /// stencil plane likewise. A clear of the same attachment wins.
    u8 color_load_discard_mask{0};
    bool depth_load_discard{false};
    bool stencil_load_discard{false};
    /// BackendRenderPassDesc::color_contents_undefined and its depth and
    /// stencil: the encoder that begins this pass loads them DontCare. Unlike
    /// a discard marker they stop no merge (an open encoder with the same
    /// attachments carries on with their contents), and they belong to the
    /// first begin alone: loads_what_was_drawn drops them for a later one.
    u8 color_undefined{0};
    bool depth_undefined{false};
    bool stencil_undefined{false};
    /// What its draws reach of the memory the GPU writes, and the draws of the
    /// passes folded into it where they have an object of their own. Null when
    /// that is not known of all of them.
    std::shared_ptr<const GpuAccess> access;
    std::vector<std::shared_ptr<const GpuAccess>> more_access;

    template <class Visit>
    void each_access(Visit&& visit) const {
        if (access) visit(*access);
        for (const auto& reached : more_access) visit(*reached);
    }
    /// @p other's draws are drawn by this pass as well.
    void join_access(const CsBeginPass& other) {
        if (!access) return;
        if (!other.access) {
            access.reset();
            more_access.clear();
            return;
        }
        const auto join = [&](const std::shared_ptr<const GpuAccess>& reached) {
            if (reached == access || std::find(more_access.begin(), more_access.end(), reached) != more_access.end()) {
                return;
            }
            more_access.push_back(reached);
        };
        join(other.access);
        for (const auto& reached : other.more_access) join(reached);
    }

    /// Make this a descriptor that begins the pass again after draws of it
    /// were encoded: every attachment loads what they stored.
    void loads_what_was_drawn() noexcept {
        preserve = true;
        clear_color = false;
        color_clear_mask = 0;
        clear_depth = false;
        clear_stencil = false;
        color_load_discard_mask = 0;
        depth_load_discard = false;
        stencil_load_discard = false;
        color_undefined = 0;
        depth_undefined = false;
        stencil_undefined = false;
    }
};

/// One resolved compute dispatch. Handles are retained `id<MTL*>` until the
/// worker finishes the list that contains them.
struct CsCompute {
    void* pipeline{nullptr};
    // Sized by the shared contract, not by a literal: the geometry-expansion
    // window raised BACKEND_MAX_COMPUTE_BUFFERS to 26 while this stayed 22, so
    // binding gs_in/gs_out/gs_counter/gs_index wrote past the array into
    // buffer_off and textures, and the encoder never bound them.
    std::array<void*, graphics::BACKEND_MAX_COMPUTE_BUFFERS> buffers{};
    std::array<usize, graphics::BACKEND_MAX_COMPUTE_BUFFERS> buffer_off{};
    std::array<void*, 16> textures{};
    /// 0..7 are s#, 8..15 their border twins.
    std::array<void*, 16> samplers{};
    /// Inline constants at buffer index 0, when the kernel has a push block.
    std::vector<u8> constants;
    /// BackendDispatchCall::explicit_ordering, for a direct dispatch with no
    /// ordered workgroups: it may overlap an adjacent dispatch that is also
    /// explicit, unless an ordering barrier was recorded between them.
    bool explicit_order{false};
    /// BackendDispatchCall::independent_group.
    u32 independent_group{0};
    u32 ordered_workgroup_base_offset{0};
    u32 gx{0};
    u32 gy{0};
    u32 gz{0};
    u32 tx{1};
    u32 ty{1};
    u32 tz{1};
    /// Non-null for a GPU-sourced dispatch: gx/gy/gz are unused and Metal reads
    /// the three threadgroup counts from this buffer at indirect_offset.
    void* indirect_args{nullptr};
    usize indirect_offset{0};
    std::array<void*, BACKEND_MAX_DESCRIPTOR_SETS> descriptor_tables{};
    /// Byte offset of each table's words in descriptor_tables[set] (a slab
    /// slice, MetalArgumentSlabPool).
    std::array<usize, BACKEND_MAX_DESCRIPTOR_SETS> descriptor_offsets{};
    std::vector<void*> resident;
    /// CBV/SRV/sampler resources precede UAV, unknown-set and typed storage
    /// resources. Zero keeps conservative RW usage (also for persistent logs).
    u32 resident_read_count{0};
    /// As CsDraw::resident_logs.
    std::vector<MetalResidentToken> resident_logs;
    /// BackendDispatchCall::access.
    std::shared_ptr<const GpuAccess> access;
};

/// Written once, from Metal's completion queue, when the command buffer that
/// ends at a recorded timestamp retires.
struct MetalTimestampCell {
    std::atomic<bool> done{false};
    std::atomic<u64> gpu_ns{0};
};

/// Serial command-stream thread. The guest records ops; this thread is the
/// sole owner of `MetalCommandRecorder`. INTERVAL_ONE waits for a drawable;
/// IMMEDIATE takes a pending drawable or skips only the layer blit.
/// texture_resource_root() answers (the texture a handle views, or nullptr
/// for a non-texture), remembered across lists (metal_submit_queue_encode.mm).
///
/// The store-elision plan, the encoder's own-encoder test and the record-time
/// fold classify every texture and resident resource of every draw. Uncached,
/// each first sight per list costs an associated-object lookup (a runtime-wide
/// lock and two hash maps) and a hash-node allocation: about a fifth of the
/// encode worker's measured time. An entry retains its handle, so its address
/// cannot name another object while the entry lives; a root is the handle
/// itself or the parent a view retains. flush() releases every entry. A full
/// probe run replaces its home slot.
///
/// Sized for a frame's distinct handles: the memo lives for a frame and
/// flushes at three quarters full, so a frame that names more handles than
/// that resolves them again through the associated-object lookup. The D3D12
/// replay bench (4,096 textures, their views, buffers) named more than the
/// 3,072 that 4,096 slots held and spent ~5% of the replay thread there.
/// 16,384 slots (256 KiB, allocated on first use) hold 12,288.
class HandleRootMemo {
public:
    static constexpr usize kSlots = 16384;
    static constexpr usize kProbe = 8;

    HandleRootMemo() = default;
    ~HandleRootMemo();
    HandleRootMemo(const HandleRootMemo&) = delete;
    HandleRootMemo& operator=(const HandleRootMemo&) = delete;

    /// texture_resource_root(@p handle): the texture a texture handle was
    /// viewed from (or itself), nullptr for anything that is not a texture.
    void* root_of(void* handle);
    /// Release every handle the memo holds.
    void flush();
    usize size() const noexcept { return m_used.size(); }

private:
    struct Slot {
        void* key{nullptr};
        void* root{nullptr};
    };
    Slot* m_slots{nullptr};
    /// The slots that hold a handle: a flush visits no other.
    std::vector<u32> m_used;
};

/// A recorded operation's own data, on the heap: only the active payload
/// occupies storage, and moving an op transfers a pointer rather than copying
/// several kilobytes of mostly unused optional storage. Ordinary replayable
/// captures still deep-copy their payloads on submission. One thread records
/// a payload and another frees it, thousands of times a frame, so the storage
/// is recycled (block_recycler.hpp).
template <class T>
class OpPayload {
public:
    OpPayload() = default;
    /// A payload in its initial state, to be filled where it stays.
    explicit OpPayload(std::in_place_t) : m_value(::new (Storage{}.allocate(1)) T{}) {}
    explicit OpPayload(T&& value) : m_value(::new (Storage{}.allocate(1)) T(std::move(value))) {}
    OpPayload(const OpPayload& other)
        : m_value(other ? ::new (Storage{}.allocate(1)) T(*other) : nullptr) {}
    OpPayload& operator=(const OpPayload& other) {
        if (this != &other) *this = OpPayload(other);
        return *this;
    }
    OpPayload(OpPayload&&) noexcept = default;
    OpPayload& operator=(OpPayload&&) noexcept = default;
    OpPayload& operator=(T&& value) { return *this = OpPayload(std::move(value)); }
    explicit operator bool() const noexcept { return bool(m_value); }
    T& operator*() noexcept { return *m_value; }
    const T& operator*() const noexcept { return *m_value; }
    T* operator->() noexcept { return m_value.get(); }
    const T* operator->() const noexcept { return m_value.get(); }
private:
    using Storage = RecyclingAllocator<T, sizeof(T)>;
    struct Free {
        void operator()(T* value) const noexcept {
            std::destroy_at(value);
            Storage{}.deallocate(value, 1);
        }
    };
    std::unique_ptr<T, Free> m_value;
};

class MetalSubmitQueue {
public:
    /// Leaked: a Metal completed-handler can fire after static destruction
    /// and lock m_mu ("mutex lock failed: Invalid argument" -> abort). Inline:
    /// a draw asks for it several times (recording_generation per bind).
    static MetalSubmitQueue& instance() {
        static MetalSubmitQueue* queue = new MetalSubmitQueue();
        return *queue;
    }

    /// Passes that continued in the encoder of the pass before them, and
    /// merged passes whose draw then needed an encoder of its own (see
    /// m_open_pass_ended). Monotonic, for tests and diagnostics.
    /// Encoders begun without their pass's depth-stencil view
    /// (plan_depth_free), and draws that had to reattach it.
    [[nodiscard]] u64 depth_free_encoders() const noexcept {
        return m_depth_free_encoders.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 depth_free_fallbacks() const noexcept {
        return m_depth_free_fallbacks.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 passes_continued() const noexcept {
        return m_passes_continued.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 passes_restarted() const noexcept {
        return m_passes_restarted.load(std::memory_order_relaxed);
    }
    /// Draws whose pass's encoder was not open when the encoder reached them
    /// -- another thread's submit (or op) came between the pass's BeginPass
    /// and the draw, so the BeginPass went into an earlier list (or an op
    /// closed its encoder) -- and which the encoder placed by reopening the
    /// pass, loading what its earlier encoder stored (reopen_pass). And
    /// draws it could not place at all: no pass with that id is open (its
    /// EndPass came first, or its BeginPass was never recorded), or Metal
    /// gave no encoder. Monotonic, for tests and diagnostics
    /// (GraphicsBackendDevice::draw_encode_counts).
    [[nodiscard]] u64 draws_reopened() const noexcept {
        return m_draws_reopened.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 draws_dropped() const noexcept {
        return m_draws_dropped.load(std::memory_order_relaxed);
    }
    /// Clear-only passes folded into the pass recorded after them, colour
    /// clears merged into the clear recorded before them included.
    /// Monotonic, for tests and diagnostics.
    [[nodiscard]] u64 clears_folded() const noexcept {
        return m_clears_folded.load(std::memory_order_relaxed);
    }
    /// Colour or depth attachments whose store was skipped because the next
    /// pass clears them before anything can read the stored bytes. Monotonic,
    /// for tests.
    [[nodiscard]] u64 stores_elided() const noexcept {
        return m_stores_elided.load(std::memory_order_relaxed);
    }
    /// Attachments a pass loaded DontCare because a discard marker
    /// (CsBeginPass::discard_only) reached them. Monotonic, for tests.
    [[nodiscard]] u64 loads_discarded() const noexcept {
        return m_loads_discarded.load(std::memory_order_relaxed);
    }
    /// Compute encoders begun concurrent (CsCompute::explicit_order and
    /// independent_group).
    /// Monotonic, for tests.
    [[nodiscard]] u64 concurrent_compute_encoders() const noexcept {
        return m_concurrent_compute_encoders.load(std::memory_order_relaxed);
    }
    /// Barriers put between two dispatches of one compute encoder.
    /// Monotonic, for tests.
    [[nodiscard]] u64 dispatch_barriers() const noexcept {
        return m_dispatch_barriers.load(std::memory_order_relaxed);
    }
    /// Copies/fills folded into a compute encoder (fold_buffer_blit).
    /// Monotonic, for tests.
    [[nodiscard]] u64 folded_blits() const noexcept {
        return m_folded_blits.load(std::memory_order_relaxed);
    }
    /// pass-fold (slim_record.hpp): BeginPasses folded at record time into
    /// the pass recorded just before them (each one an encode-time continue
    /// that no longer needs recording), and folded passes split again before
    /// a draw that may need an encoder boundary (each re-recording one
    /// BeginPass, which the encoder then continues). So the passes that
    /// share an encoder with the pass before them number
    /// passes_continued() + passes_folded() - folds_split() whether folding
    /// is on or off. Monotonic, for tests and diagnostics. The recording
    /// side counts these as plain integers under m_mu (a shared atomic line
    /// per draw would cost the recording thread a cross-core transfer), so
    /// reading one takes the lock.
    [[nodiscard]] u64 passes_folded() {
        std::lock_guard<std::mutex> lock(m_mu);
        // Encode lanes fold spliced lists on their own queues.
        return m_passes_folded +
               m_lane_passes_folded.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 folds_split() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_folds_split;
    }
    /// BeginPass and EndPass ops the encode thread has taken off submitted
    /// lists, published once per list when it is encoded. Monotonic, for
    /// tests and diagnostics.
    [[nodiscard]] u64 begin_passes_encoded() const noexcept {
        return m_begin_passes_encoded.load(std::memory_order_relaxed);
    }
    [[nodiscard]] u64 end_passes_encoded() const noexcept {
        return m_end_passes_encoded.load(std::memory_order_relaxed);
    }
    /// push-intern: push blocks copied into a recording's arena, and blocks
    /// that shared the copy of the stage's previous, equal block. Monotonic;
    /// plain under m_mu like passes_folded().
    /// pass-continue (delta_record.hpp): EndPass ops never recorded because
    /// the next pass folded in, and owed ones recorded before another op.
    [[nodiscard]] u64 ends_elided() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_ends_elided;
    }
    [[nodiscard]] u64 ends_materialized() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_ends_materialized;
    }
    [[nodiscard]] u64 push_blocks_copied() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_push_blocks_copied;
    }
    [[nodiscard]] u64 push_blocks_shared() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_push_blocks_shared;
    }
    /// delta-record (delta_record.hpp): draws recorded as deltas, the
    /// keyframes among them, their DeltaDraw bytes, the handles they took a
    /// reference on, and draws resolved again because the recording changed
    /// under them. Monotonic; plain under m_mu like passes_folded().
    struct DeltaCounters {
        u64 draws{0};
        u64 keyframes{0};
        u64 bytes{0};
        u64 retains{0};
        u64 retries{0};
        u64 runs{0};
    };
    [[nodiscard]] DeltaCounters delta_counters() {
        std::lock_guard<std::mutex> lock(m_mu);
        return m_delta;
    }
    /// The calling thread's draw to resolve its next delta draw into, reset
    /// to an unbound draw (every handle null, every count zero).
    [[nodiscard]] static CsDraw& delta_scratch();
    /// Record the calling thread's scratch draw (delta_scratch()) in pass
    /// @p pass_id as the fields that differ from the draw recorded before it
    /// in this stream -- every field at a keyframe point. Its push blocks are
    /// the caller's bytes (push_pending), interned here. @p gen is the
    /// recording generation its bind stamps were taken for: returns false,
    /// recording nothing, when the recording changed since; the caller then
    /// resolves the draw again. Only while appends_in_place().
    [[nodiscard]] bool record_draw_delta(u64 gen, u64 pass_id);
    /// Whether a draw recorded now may go through record_draw_delta.
    [[nodiscard]] bool delta_eligible() const noexcept {
        return appends_in_place();
    }
    /// Tests only: the encode thread appends cs_draw_state_hash() of every
    /// draw it encodes, full or delta, to @p sink (nullptr: stop). Change it
    /// only while the queue is drained.
    static void set_encode_hash_sink_for_test(std::vector<u64>* sink) noexcept;
    /// Tests only: a deliberate defect, for the golden test's RED arm.
    enum class DeltaMutation : u8 { None, NoRecordingKeyframe, NoChainKeyframe };
    static void set_delta_mutation_for_test(DeltaMutation mutation) noexcept;
    /// Tests only: what an append hook is told about the op just recorded.
    enum class TestAppendKind : u8 { Other, DownloadTexture, CopyBuffer };
    using AppendHook = void (*)(TestAppendKind kind, void* context);
    /// Tests only: called on the recording thread just after an op recorded
    /// through append() has joined the immediate stream (m_mu released), so
    /// a test can make another thread submit between an op's record and
    /// whatever its recorder does next -- the window a completion generation
    /// read after recording falls into. nullptr: none. Change it only while
    /// no other thread records.
    static void set_append_hook_for_test(AppendHook hook,
                                         void* context) noexcept;
    /// Tests only: VITREO_METAL_PASS_MERGE as if set to @p merge
    /// (std::nullopt: the environment again). Change it only while the queue
    /// is drained: the encoder reads it per op.
    static void set_pass_merge_for_test(std::optional<bool> merge) noexcept;

    /// Block until the previously submitted list has been encoded and the
    /// GPU has finished the back-buffer → staging copy. Safe to draw into
    /// the same back buffer afterward. Does not wait for a drawable.
    void wait_encoded();

    /// Record a new render pass. Returns the pass id that Draw / EndPass
    /// for this pass must carry so a recycled encoder cannot accept a
    /// draw that belonged to an already-ended pass.
    u64 record_begin_pass(CsBeginPass pass);
    void record_draw(OpPayload<CsDraw>&& draw, u64 pass_id);
    void record_draw(CsDraw&& draw, u64 pass_id) {
        record_draw(OpPayload<CsDraw>(std::move(draw)), pass_id);
    }
    void record_end_pass(u64 pass_id);
    /// While this thread captures a command list whose last operations are a
    /// draw and the EndPass of @p pass_id: record_resumed_draw may add a draw.
    [[nodiscard]] static bool capture_can_resume(u64 pass_id) noexcept;
    /// False when a diagnostic keeps every pass an encoder of its own.
    [[nodiscard]] static bool passes_may_join() noexcept;
    /// Record @p draw as the draw of another pass with the attachments of
    /// @p pass_id, loaded, begun right after that one ended: what BeginPass,
    /// Draw and EndPass say in three operations, in one. False, recording
    /// nothing, unless capture_can_resume(@p pass_id).
    [[nodiscard]] bool record_resumed_draw(OpPayload<CsDraw>&& draw, u64 pass_id);
    void record_resolve(void* src, void* dst, u32 src_level = 0,
                        u32 src_slice = 0, u32 dst_level = 0,
                        u32 dst_slice = 0);
    void record_blit_region(void* src, u32 src_x, u32 src_y, void* dst,
                            u32 dst_x, u32 dst_y, u32 width, u32 height,
                            u32 src_level = 0, u32 src_slice = 0,
                            u32 dst_level = 0, u32 dst_slice = 0,
                            u32 depth = 1, u32 src_z = 0, u32 dst_z = 0);
    /// Blit a box of `texture` into `buffer` (both retained until the op has
    /// executed), in order with the work recorded around it. With
    /// record_upload_texture it moves texels between textures whose pixel
    /// formats differ but whose bytes are the same (D3D copies within a
    /// format family, block-compressed <-> uncompressed reinterpretation),
    /// or between overlapping regions of one texture.
    void record_download_texture(void* texture, u32 level, u32 slice, u32 x,
                                 u32 y, u32 z, u32 width, u32 height,
                                 u32 depth, void* buffer, usize bytes_per_row,
                                 usize bytes_per_image,
                                 usize buffer_offset = 0, u32 options = 0);
    /// Blit `staging` (an MTLBuffer the queue retains until the op has
    /// executed) into `texture` at the given level/slice/origin, in order
    /// with the draws and dispatches recorded around it.
    void record_upload_texture(void* staging, void* texture,
                               usize bytes_per_row, usize bytes_per_image,
                               u32 width, u32 height, u32 depth,
                               u32 level, u32 slice, u32 x, u32 y, u32 z,
                               u32 options = 0, usize staging_offset = 0);
    void record_copy_buffer(void* src, void* dst, usize size,
                            usize src_offset = 0, usize dst_offset = 0);
    /// A buffer copy that runs at the start of the list being recorded,
    /// before every op already in it, in the order such copies were recorded
    /// (m_prologue). For building a new version of a buffer in storage no
    /// recorded op names yet, from a source whose bytes do not change between
    /// the start of the list and this point (MetalBuffer::rename_storage):
    /// the GPU does the copy and no render pass is split for it. Returns the
    /// recording generation the copy belongs to, or 0 when this thread does
    /// not record into the shared stream (immediate encoding, command-list
    /// capture) or a tiled resource needs its blits fenced; the caller then
    /// takes another route.
    [[nodiscard]] u64 record_prologue_copy(void* src, void* dst, usize size,
                                           usize src_offset, usize dst_offset);
    /// Every byte of [offset, offset + size) of @p dst set to @p value.
    void record_fill_buffer(void* dst, usize offset, usize size, u8 value);
    /// Run @p encode on the encode thread, in stream order, with the open
    /// render or compute encoder ended: it receives the id<MTLCommandBuffer>
    /// and encodes (and ends) encoders of its own. What it captures lives
    /// until the op is released; GPU lifetime is the command buffer's
    /// (retained references) or the closure's own completion handler.
    void record_encode(std::function<void(void* command_buffer)> encode);
    void record_generate_mips(void* texture);
    void record_compute(CsCompute&& compute,
                        std::optional<unsigned> flat_uav_counter_span = std::nullopt);
    /// Record a timeline signal or wait, in order with the draws around it.
    /// `event` is an id<MTLSharedEvent>; the queue retains it until the op
    /// retires, so a fence released by the guest mid-frame stays alive.
    // -- Command lists ------------------------------------------------------
    //
    // `Op` is private, so the queue owns the recordings and hands out ids. The
    // backend's BackendCommandList is a thin shell over one of these.
    using CommandListId = u64;

    /// A new, empty recording. Zero is never a valid id.
    /// The shell keeps this opaque ownership token while it owns the id.
    /// Recording/size access through it is confined to that list's caller;
    /// submission, reset and destruction still use the ordered registry path.
    using CommandListAccess = std::shared_ptr<void>;
    [[nodiscard]] CommandListId create_command_list(CommandListAccess* access = nullptr);
    void destroy_command_list(CommandListId id);
    /// Direct THIS THREAD's recorded operations into @p id. One capture per
    /// thread; nesting is refused.
    /// With `access` (command_list_access) the list is reached without the
    /// process-wide registry and its lock.
    [[nodiscard]] bool begin_capture(CommandListId id, const CommandListAccess& access = {});
    [[nodiscard]] bool end_capture(CommandListId id);
    /// Append a copy of @p id's operations to the recording stream, retaining
    /// every handle again so the list remains replayable.
    /// @p once: the operations move, with their references, and the list
    /// is left empty (BackendDevice::submit_command_list_once).
    [[nodiscard]] bool submit_command_list(CommandListId id, bool once = false);
    [[nodiscard]] usize command_list_size(CommandListId id, const CommandListAccess& access = {});
    /// BackendCommandList::move_tail.
    [[nodiscard]] bool move_command_list_tail(CommandListId id, const CommandListAccess& access, usize tail,
                                              usize before);
    void reset_command_list(CommandListId id);
    /// BackendCommandList::join_passes.
    [[nodiscard]] bool join_command_list_passes(CommandListId id, const CommandListAccess& access);
    /// Tests only: the operations recorded and not yet submitted, a line
    /// each, their passes numbered in order of appearance.
    [[nodiscard]] std::vector<std::string> recording_for_test();
    /// Tests only, once the GPU has finished: the encoder's side of the queue.
    [[nodiscard]] const MetalCommandRecorder* recorder_for_test() const noexcept { return m_recorder.get(); }

    // -- Relocated capture (BackendCommandList::begin_relocated_capture) ----
    //
    // A D3D11 deferred context translates a draw when it records it, and the
    // list executes later: a Map(WRITE_DISCARD) or an UpdateSubresource on
    // either context may rename a buffer the draw binds in between. So the
    // draw's buffer bindings are not storage but relocations, resolved
    // against the storage published when the list is spliced into the
    // stream, and stamped with that recording's generation. Nothing about
    // the bound buffers is touched at capture: no handle(), no pin, no
    // generation stamp.
    enum class RelocField : u8 {
        Vertex,            ///< CsDraw::vertex_buffers / vertex_offsets[slot]
        Index,             ///< CsDraw::index_buffer / index_offset
        Indirect,          ///< CsDraw::indirect_args / indirect_offset
        VertexConstant,    ///< CsDraw::vs_cbuffer / vs_cbuffer_off[slot]
        FragmentConstant,  ///< CsDraw::ps_cbuffer / ps_cbuffer_off[slot]
        FragmentUav,       ///< CsDraw::ps_uav_buffer / ps_uav_buffer_off[slot]
        FragmentUavCounter,  ///< CsDraw::ps_uav_counter / _off[slot]
        /// Typed-buffer views (`typed`): the alias texture in
        /// CsDraw::textures[slot] / vertex_textures[slot] (shader-resource,
        /// read) or textures[BACKEND_UAV_TEXTURE_BASE + slot] (UAV,
        /// written), its storage made resident in the matching half.
        FragmentTyped,
        VertexTyped,
        FragmentUavTyped,
        /// Descriptor tables (`table`): CsDraw::vs_descriptor_tables /
        /// ps_descriptor_tables[slot = set], published at splice; what they
        /// reach is made resident in the read or the written half
        /// (`written`).
        VertexTable,
        FragmentTable,
    };
    struct CaptureReloc {
        /// Index of the Draw op in its list.
        u32 op{0};
        RelocField field{RelocField::Vertex};
        u8 slot{0};
        /// The table's residency is written (the u# set, or a table some
        /// shader writes through), not read.
        bool written{false};
        /// The buffer object, which outlives the list (its frontend holds
        /// a reference for the recording's life).
        const MetalBackendBuffer* buffer{nullptr};
        /// A typed-buffer view, held as the buffer is (its view record
        /// owns it).
        MetalBackendTextureBuffer* typed{nullptr};
        /// A descriptor table's words as the draw captured them.
        std::shared_ptr<const MetalRelocatedTable> table;
        /// The binding's offset into the buffer; the storage's own offset
        /// is added at splice.
        u64 bind_offset{0};
        /// Set at splice (splice_captured): the buffer's or view's entry in
        /// the splice's SpliceWork::sources, or for a table, its sources'
        /// entries at SpliceWork::table_sources[table_first, +table_count).
        u32 source{0};
        u32 table_first{0};
        u32 table_count{0};
    };
    /// A splice's relocations and the native storage its sources had at the
    /// splice, for applying them later (splice_apply) on an encode lane.
    struct SpliceWork;
    /// begin_capture, with this thread's draws recorded relocated.
    [[nodiscard]] bool begin_relocated_capture(CommandListId id, const CommandListAccess& access = {});
    /// BackendCommandList::reserve_relocated: capacity for an open list
    /// nothing is capturing into (capture appends without a lock).
    void reserve_command_list(CommandListId id, const CommandListAccess& access,
                              usize operations, usize relocations);
    [[nodiscard]] bool repeat_relocated_draw(CommandListId id,
        const CommandListAccess& access, usize begin, usize end,
        u32 indirect_stride = 0);
    /// Whether this thread captures relocated.
    [[nodiscard]] static bool relocating_capture() noexcept {
        return t_capture_relocs != nullptr;
    }
    [[nodiscard]] static std::shared_ptr<MetalDrawResources>
        capture_draw_resources();
    /// fill_backend_draw, relocating: one buffer binding of the draw being
    /// resolved. The next Draw op this thread captures carries it.
    static void note_capture_reloc(RelocField field, u8 slot,
                                   const MetalBackendBuffer* buffer,
                                   u64 bind_offset);
    /// fill_backend_draw, relocating: a typed-buffer view (FragmentTyped,
    /// VertexTyped or FragmentUavTyped) bound at @p slot.
    static void note_capture_typed(RelocField field, u8 slot,
                                   MetalBackendTextureBuffer* typed);
    /// fill_backend_draw, relocating: descriptor set @p set of a stage
    /// (VertexTable or FragmentTable), as @p table captured it.
    static void note_capture_table(RelocField field, u8 set, bool written,
                                   std::shared_ptr<const MetalRelocatedTable> table);
    /// Forget the relocations of a draw whose resolution was abandoned.
    static void discard_pending_relocs() noexcept { t_pending_relocs.clear(); }
    /// The relocated capture on this thread met what it cannot carry: an op
    /// other than BeginPass / Draw / EndPass, or a binding that is not a
    /// relocatable buffer. Sticky until the next begin_relocated_capture.
    static void fail_relocated_capture(const char* why) noexcept;
    /// Why this thread's relocated capture failed, or null.
    [[nodiscard]] static const char* relocated_capture_failure() noexcept {
        return t_relocate_failure;
    }
    /// Draw ops this thread captured since begin_relocated_capture.
    [[nodiscard]] static u32 relocated_capture_draws() noexcept {
        return t_relocated_draws;
    }
    /// Discard ops [@p ops, end) of @p id and the relocations of those ops.
    [[nodiscard]] bool rollback_command_list(CommandListId id, usize ops);
    [[nodiscard]] usize command_list_relocations(CommandListId id);
    /// Move ops [@p begin, @p end) of @p id into the stream, in order after
    /// everything recorded so far, as submit_command_list appends a list:
    /// each relocation resolved against the storage its buffer publishes
    /// now, retained, and stamped for the recording being built
    /// (note_gpu_bind); a typed-buffer view's alias rebuilt over the storage
    /// of now; a descriptor table published into an argument buffer of its
    /// own with its relocated slots resolved (the captured words are never
    /// patched in place). A draw whose index or argument buffer has no
    /// storage, or whose table cannot be published, is dropped, as
    /// fill_backend_draw drops it. A range moves once; the
    /// list cannot be submitted after a splice. False (nothing moved): no
    /// such list, a bad range, or this thread captures.
    [[nodiscard]] bool splice_captured(CommandListId id, usize begin,
                                       usize end);

    void record_signal_fence(void* event, u64 value);
    /// Record a timestamp: when encoded, the command buffer is split here and
    /// @p cell receives that buffer's GPUEndTime once the GPU retires it.
    void record_timestamp(std::shared_ptr<MetalTimestampCell> cell);
    void record_wait_fence(void* event, u64 value);
    /// What a debug-marker op does (GraphicsBackendDevice::push_debug_group
    /// and friends).
    enum class DebugMarker : u8 { Push, Pop, Signpost };
    /// Record a debug group push / pop or a signpost in command order; the
    /// worker applies it to the encoder open at that point
    /// (MetalCommandRecorder::push_debug_group).
    void record_debug_marker(DebugMarker kind, std::string label);
    /// Tiled resources (metal_tiled.hpp): a tile-mapping update, run on the
    /// Metal 4 queue between the work recorded before it and after it.
    void record_tile_mapping(std::shared_ptr<MetalTileMappingBatch> batch);
    /// Everything recorded before completes before anything after starts
    /// (ID3D11DeviceContext2::TiledResourceBarrier): tiled resources that
    /// share pool memory are distinct Metal resources, so hazard tracking
    /// does not order them.
    void record_tiled_barrier();
    /// GraphicsBackendDevice::attachment_barrier, or with @p transition
    /// attachment_transition (Op::fence_value 1): the scope ends the open
    /// pass only if it is one of its attachments, not if it may alias one.
    void record_attachment_barrier(void* texture = nullptr,
                                   bool transition = false);
    /// @p fragment_only: GraphicsBackendDevice::ordering_barrier_fragment
    /// (Op::fence_value 1).
    void record_ordering_barrier(bool fragment_only = false);
    /// GraphicsBackendDevice::stage_barrier (Op::fence_value: before | after << 8).
    void record_stage_barrier(u32 before, u32 after);
    /// Drop a destroyed swapchain's present staging. Must be called from the
    /// swapchain's destructor: the staging pair is keyed by chain pointer, so
    /// without this the textures outlive the surface and a later chain could
    /// be allocated at the same address and inherit them.
    void forget_swapchain(const MetalSwapchain* swapchain);

    /// @p sync_interval is the DXGI / D3D9 presentation interval: 0 is
    /// immediate, n > 0 keeps the frame up for at least n refreshes.
    void record_present(MetalSwapchain* swapchain, void* src_texture,
                        u32 width, u32 height, u32 sync_interval,
                        u32 src_x = 0, u32 src_y = 0);

    /// Hand the current recording to the worker. One list pending/encoding.
    ///
    /// A flush does not wait for the GPU (Learn, ID3D11DeviceContext::Flush:
    /// "Flush operates asynchronously"); only the worker handoff and a deep
    /// cap on GPU-incomplete lists (kMaxListsInFlight, a memory bound) hold
    /// it. A list carrying a Present is the frame throttle: it waits until
    /// the present the frame latency back has retired (present_pacing.hpp),
    /// which also bounds the renaming memory the DISCARD pool needs. While it
    /// waits, the calling thread's PresentWaitUnlock (if any) gives up the
    /// frontend's API locks.
    [[nodiscard]] u64 submit();

    /// True when submitting a Present would wait right now: what
    /// DXGI_PRESENT_DO_NOT_WAIT turns into DXGI_ERROR_WAS_STILL_DRAWING.
    [[nodiscard]] bool submit_would_block();

    /// Wait until the GPU has retired @p generation. This is the completion
    /// primitive for one submitted command list; later lists do not extend
    /// the wait.
    [[nodiscard]] bool wait_for_generation(u64 generation);

    /// Submit any recording, then wait until it is GPU-complete and any
    /// present has finished. Safe for readback and teardown.
    void drain();
    /// Submit any recording and wait until every list is GPU-complete, but
    /// not for a present to reach the display: a texture readback needs the
    /// writes recorded before it, and a present writes no guest texture.
    /// drain() also waits out nextDrawable, up to a refresh per frame in
    /// flight, which stalled every D3D9 GetRenderTargetData.
    void drain_for_readback();
    /// Generation the next submitted list will carry. Work recorded now
    /// belongs to this generation, so a resource bound now is live until
    /// completed_generation() reaches it.
    [[nodiscard]] u64 recording_generation();
    /// The generation the calling thread's most recent operation went into
    /// on the immediate stream, taken under m_mu as the op joined the
    /// recording. Never one before the op's own: a recording_generation()
    /// read before recording names the open recording, which another thread
    /// can submit before the op joins it, and the op then lands in the next
    /// one -- this reports that one. And always one that is submitted when
    /// the recording is flushed, since it holds the op. A completion that
    /// must cover work this thread just recorded (a query's count, a
    /// statistics record) waits for this. 0: the op was captured into a
    /// command list (its generation is not known until it is executed), or
    /// this thread has recorded nothing. An EndPass owed by pass-continue
    /// records nothing and leaves it unchanged.
    [[nodiscard]] static u64 last_recorded_generation() noexcept {
        return t_recorded_generation;
    }

    /// Highest generation the GPU has finished. Anything at or below this is
    /// retired and its storage may be reused.
    [[nodiscard]] u64 completed_generation();
    /// True while this thread directs its recorded operations into a
    /// command list rather than the immediate stream.
    [[nodiscard]] static bool thread_capturing() noexcept {
        return t_capture != nullptr;
    }
    /// Explicit encoder lease used by synchronous D3D12 replay. Only the owning
    /// thread bypasses recording; other producers keep the shared queued path.
    [[nodiscard]] std::unique_ptr<BackendImmediateExecution> begin_immediate();
    [[nodiscard]] bool immediate_on_this_thread() const noexcept;
    [[nodiscard]] std::shared_ptr<GpuCompletion> flush_immediate(bool retire_generation = false);
    void shutdown();

    // -- Independent stream (metal_submit_queue_independent.mm) -------------
    //
    // Everything recorded runs in one Metal command queue, in the order it was
    // submitted. A guest queue whose work must not wait for that of others
    // (D3D12_COMMAND_QUEUE_PRIORITY_HIGH) records into the same recording, but
    // its lists are encoded by a second thread into a second command queue:
    // only fences order the two.

    /// What the calling thread records belongs to: no guest queue (None: work
    /// no fence of the guest orders, such as initial contents), a guest queue
    /// in the shared stream, or one in the independent stream.
    enum class Work : u8 { None, Queue, Independent };
    /// Set what this thread records from now on; the work it recorded for
    /// another stream is submitted first. Returns what it was. Independent
    /// becomes Queue where there is no second command queue, and while the
    /// process shares resources with another one (their contents are pulled
    /// and published in the shared stream).
    Work set_work(Work work);
    [[nodiscard]] static Work work() noexcept { return t_work; }
    /// The shared and the independent stream wait for each other here: what
    /// this thread records next as Work::None runs after everything recorded
    /// so far, and before every independent list submitted after it.
    void join_independent();
    /// Submit the recording. The newest independent generation: complete once
    /// everything this thread recorded as Work::Independent is.
    [[nodiscard]] u64 submit_independent();
    /// Independent lists complete in their own order: whether @p generation,
    /// from submit_independent(), and all before it have.
    [[nodiscard]] bool independent_complete(u64 generation) const noexcept {
        return m_independent_done.load(std::memory_order_acquire) >= generation;
    }
    [[nodiscard]] bool wait_for_independent(u64 generation);
    /// The newest independent generation submitted (0: none).
    [[nodiscard]] u64 independent_generation() const noexcept {
        return m_independent_submitted.load(std::memory_order_acquire);
    }
    /// Lists of the shared stream the GPU has not finished.
    [[nodiscard]] u64 stream_lists_in_flight();
    /// The second id<MTLCommandQueue>, null while there is none.
    [[nodiscard]] void* independent_queue() const noexcept {
        return m_independent_queue.load(std::memory_order_acquire);
    }
    /// Commit @p command_buffer (an id<MTLCommandBuffer> of the device's
    /// command queue) that gives a new resource its contents outside every
    /// recording: independent lists submitted from now on wait for it.
    void commit_unordered(void* command_buffer);
    /// While one lives, what its thread records counts as Work::None's: no
    /// fence of the guest orders it.
    class UnorderedScope {
    public:
        UnorderedScope() noexcept { ++t_unordered; }
        ~UnorderedScope() { --t_unordered; }
        UnorderedScope(const UnorderedScope&) = delete;
        UnorderedScope& operator=(const UnorderedScope&) = delete;
    };

    MetalSubmitQueue(const MetalSubmitQueue&) = delete;
    MetalSubmitQueue& operator=(const MetalSubmitQueue&) = delete;

private:
    MetalSubmitQueue();
    ~MetalSubmitQueue();
    /// An encode lane: a queue with no thread of its own, used only by one
    /// lane worker to fold and encode a spliced command list (encode_block).
    struct LaneTag {};
    explicit MetalSubmitQueue(LaneTag) noexcept;
    /// The encoder of the independent stream: used only by its thread
    /// (independent_main), it encodes into @p native_queue.
    struct IndependentTag {};
    MetalSubmitQueue(IndependentTag, void* native_queue) noexcept;

    enum class OpKind : u8 {
        BeginPass,
        Draw,
        /// delta-record (delta_record.hpp): one or more consecutive draws of
        /// one pass, each a DeltaDraw in the recording's delta arena
        /// (run / run_bytes / run_draws), applied in order to the encode
        /// thread's draw state.
        DrawRun,
        EndPass,
        Resolve,
        BlitRegion,
        CopyBuffer,
        /// One byte value over blit_size bytes of blit_dst at blit_dst_offset
        /// (fillBuffer:range:value:), in order with the work around it.
        FillBuffer,
        /// A CPU upload staged in a Shared buffer and blitted into a Private
        /// texture ON THE RECORDED TIMELINE, so it lands after the draws
        /// recorded before it (UpdateSubresource ordering).
        UploadTexture,
        /// The inverse of UploadTexture: a texture box into a buffer.
        DownloadTexture,
        GenerateMips,
        Compute,
        Present,
        SignalFence,
        WaitFence,
        Timestamp,
        /// A debug group push / pop or signpost (debug_marker, debug_label).
        DebugMarker,
        /// Tiled resources: a mapping update and a full barrier.
        TileMapping,
        TiledBarrier,
        /// GraphicsBackendDevice::attachment_barrier: the open render pass
        /// ends here; the next one begins a new encoder.
        AttachmentBarrier,
        /// GraphicsBackendDevice::ordering_barrier (MetalCommandRecorder::
        /// ordering_barrier): later encoders wait for the earlier ones.
        OrderingBarrier,
        /// GraphicsBackendDevice::stage_barrier (MetalCommandRecorder::
        /// stage_barrier): later stages wait for earlier encoders' stages.
        StageBarrier,
        /// record_encode: a closure that encodes its own encoders.
        Encode,
        Exit,
    };

    struct Op {
        /// User-provided on purpose. With an implicit default constructor,
        /// `emplace_back()` and `Op op{}` VALUE-initialise, which zero-fills
        /// the whole object before the member initialisers run. Every member below
        /// has its own initialiser, so this skips only that memset.
        Op() noexcept {}
        OpKind kind{OpKind::EndPass};
        /// SignalFence / WaitFence: the event and the value.
        void* fence_event{nullptr};
        u64 fence_value{0};
        /// Timestamp only.
        std::shared_ptr<MetalTimestampCell> timestamp;
        /// DebugMarker only.
        DebugMarker debug_marker{DebugMarker::Signpost};
        std::string debug_label;
        /// TileMapping only.
        std::shared_ptr<MetalTileMappingBatch> tiles;
        /// Encode only.
        std::function<void(void*)> encode;
        /// Blits: what the operation writes (GpuAccessScope); null when that
        /// is not known.
        std::shared_ptr<const GpuAccess> access;
        u64 pass_id{0};
        /// Draw only: the draw of a pass of its own (record_resumed_draw).
        bool resumed{false};
        /// Engaged only for the op's own kind. Inactive payloads cost one
        /// pointer each, and the payload address remains stable across moves.
        OpPayload<CsBeginPass> begin;
        OpPayload<CsDraw> draw;
        OpPayload<CsCompute> compute;
        /// DrawRun only: the run's DeltaDraws, back to back.
        const u8* run{nullptr};
        u32 run_bytes{0};
        u32 run_draws{0};
        void* blit_src{nullptr};
        // AttachmentBarrier also uses blit_src: a retained texture scope,
        // or null for the unconditional boundary. Ownership is identical.
        void* blit_dst{nullptr};
        usize blit_size{0};
        /// CopyBuffer only: byte offsets into each buffer. A whole-buffer copy
        /// leaves both at zero.
        usize blit_src_offset{0};
        usize blit_dst_offset{0};
        /// FillBuffer only: the byte written.
        u8 fill_value{0};
        u32 blit_src_x{0};
        u32 blit_src_y{0};
        u32 blit_dst_x{0};
        u32 blit_dst_y{0};
        u32 blit_src_level{0};
        u32 blit_src_slice{0};
        u32 blit_dst_level{0};
        u32 blit_dst_slice{0};
        /// UploadTexture only: staging layout and the destination box.
        usize upload_bytes_per_row{0};
        usize upload_bytes_per_image{0};
        u32 upload_width{0};
        u32 upload_height{0};
        u32 upload_depth{0};
        u32 upload_dst_z{0};
        /// UploadTexture: MTLBlitOption (the plane of a depth+stencil).
        u32 upload_options{0};
        /// BlitRegion: W extent (1 for 2D textures, the level depth for a
        /// volume copy) and the W origin on each side.
        u32 blit_depth{1};
        u32 blit_src_z{0};
        u32 blit_dst_z{0};
        MetalSwapchain* swapchain{nullptr};
        void* present_src{nullptr};
        u32 present_src_x{0};   ///< source origin of the presented rectangle
        u32 present_src_y{0};
        u32 width{0};
        u32 height{0};
        bool vsync{false};
        u32 sync_interval{0};
    };
    /// The immediate stream: recorded, submitted and encoded as one list. A
    /// deque, not a vector: a frame's lists run to thousands of ops. A deque
    /// grows in fixed blocks, never relocates, and moves in O(1); its memory
    /// is only the ops actually in flight. Blocks are recycled (block_recycler.hpp):
    /// the encode thread frees a list's blocks and the next recording reuses
    /// them, instead of a large-size-class malloc and free per block.
    // Compact ops make deque nodes smaller than the recycler's default
    // large-block threshold; keep recycling every op node regardless.
    using OpList = std::deque<Op, RecyclingAllocator<Op, sizeof(Op)>>;

    void thread_main();
    struct PushArena;
    /// A stream's thread, one list: @p encoder encodes it, and what the
    /// recording lent it goes back. Clears @p busy (under m_mu) once encoded.
    void encode_list(MetalSubmitQueue& encoder, OpList& ops, PushArena& arena, u64 gpu_gen, bool& busy);
    /// /tmp/vitreo-gpu-op-dump: this list's operations in encode order.
    void dump_ops(const OpList& ops, u64 gpu_gen);
    void encode_draws(OpList& ops, u64 gpu_gen);
    /// Append captured @p ops (their BeginPass holding its attachments) to
    /// the recording under the rules a pass, draw and EndPass recorded here
    /// follow: pass-fold, pass-continue, trailing clears. m_mu held.
    void append_folded_locked(std::vector<Op>& ops);
    /// The stream's ids of passes captured under another: captured, stream.
    using PassIds = std::vector<std::pair<u64, u64>>;
    /// append_folded_locked, one operation.
    void join_op_locked(Op& op, PassIds& ids);
    struct JoinedPasses;
    /// append_folded_locked on a queue that joins closed lists: @p ops become
    /// the joined operations.
    [[nodiscard]] std::shared_ptr<JoinedPasses> join_ops(std::vector<Op>& ops);
    /// append_folded_locked for operations join_ops gave.
    void append_joined_locked(std::vector<Op>& ops, const JoinedPasses& joined);

    // -- Encode lanes (metal_submit_queue_lanes.mm) -------------------------
    // A command list a deferred context translated (splice_captured) is
    // submitted as a list of its own. The encode thread only reserves its
    // place on the Metal queue (a command buffer, enqueued in stream order)
    // and hands it to a lane worker, which folds its passes and encodes it
    // in parallel with the stream and with other lists. Metal runs the
    // command buffers of one queue in enqueue order, whichever thread
    // commits first. VITREO_METAL_ENCODE_LANES=0 splices into the stream.
    struct LaneJob {
        std::vector<Op> ops;
        u64 gen{0};
        void* command_buffer{nullptr};  ///< retained, already enqueued
        std::shared_ptr<void> keep;     ///< the capture arena its draws read
        /// Relocations still to apply to the block's draws (splice_apply).
        std::shared_ptr<SpliceWork> work;
    };
    /// Resolve a splice's relocations into @p ops from the storage snapshot
    /// in @p work, publishing tables tagged @p table_tag. Drops (and
    /// releases) a draw whose index or argument buffer or table has no
    /// storage, as fill_backend_draw rejects it.
    void splice_apply(std::vector<Op>& ops, SpliceWork& work, u64 table_tag);
    struct LanePool;
    [[nodiscard]] static bool encode_lanes_enabled() noexcept;
    /// Encode thread: reserve the block's command buffer and hand it on.
    void dispatch_block(std::vector<Op>&& ops, u64 gen,
                        std::shared_ptr<void> keep,
                        std::shared_ptr<SpliceWork> work);
    /// On a lane queue: fold, encode, commit and release one block.
    void encode_block(LaneJob& job);
    /// A lane worker's loop.
    static void lane_main(LanePool* pool, MetalSubmitQueue* lane);
    void encode_op(Op& op, u64 gpu_gen, const CsCompute*& previous_compute,
                   const Op*& present, bool keep_compute, u32 discard_colors,
                   bool discard_depth, u64& begins, u64& ends);
    /// encode_op's larger arms (metal_submit_queue_encode.mm).
    void encode_op_begin_pass(Op& op, bool profile, u32 discard_colors,
                              bool discard_depth, u64& begins);
    void encode_op_draw_run(Op& op, bool profile);
    void encode_op_timestamp(Op& op);
    void encode_op_debug_marker(Op& op);
    void encode_op_tile_mapping(Op& op, u64 gpu_gen);
    void encode_op_attachment_barrier(Op& op);
    void encode_immediate(Op&& op);
    void end_immediate();
    bool start_immediate();
    bool wait_immediate(u64 generation = 0);
    class ImmediateLease;
    static constinit thread_local MetalSubmitQueue* t_immediate;
    // Lock order is native -> m_mu. No wait for native ownership holds m_mu.
    std::mutex m_native_mutex;
    bool m_immediate_active{false};  // under m_mu, included in drain predicates
    u64 m_immediate_gen{0};         // owned by the native encoder lease
    std::optional<Op> m_immediate_compute;
    std::optional<Op> m_immediate_begin;
    /// The list's Present, or null.
    [[nodiscard]] static const Op* present_of(const OpList& ops);
    /// Copy what @p present shows out of the program's texture, at the end of
    /// the command buffer that draws it. show_present() takes it from there.
    void stage_present(const Op& present);
    void show_present(const Op* present);
    void encode_draw(const CsDraw& draw, u64 pass_id);
    /// One draw as the Draw op case encodes it: the pass-merge rules, then
    /// encode_draw. Shared by Draw and DrawRun. @p repeated: the draw stands
    /// for a pass of its own that keeps the open one's attachments.
    void encode_draw_in_pass(const CsDraw& draw, u64 pass_id, bool repeated = false);
    /// A Draw op whose repetitions step through consecutive indirect
    /// argument records (CsDraw::indirect_stride).
    void encode_indirect_run(const CsDraw& draw, u64 pass_id, bool resumed = false);
    /// Added to a draw's indirect_offset while encode_indirect_run encodes a
    /// repetition through the ordinary path. Encoder thread only.
    usize m_indirect_bias{0};
    /// D3D11.3 8.19 / D3D12 (the IA): an index fetched past the end of the
    /// bound index buffer reads 0. Metal reads whatever lies beyond, so an
    /// indexed indirect draw whose GPU-written range overruns the buffer draws
    /// garbage vertices (for example one argument buffer used with a 128 MB and
    /// a 4 MB index buffer, and StartIndexLocation 12M against the 4 MB one).
    /// The draw reads a shadow of its argument buffer with only the issued
    /// records clamped to the indices the binding holds.
    /// A preclamp scan shares its compute encoder across separate runs.
    struct ClampView {
        void* buffer{nullptr};
        usize offset{0};
        usize stride{0};
    };
    ClampView clamped_indexed_indirect_args(const CsDraw& draw, u64 pass_id,
                                             usize args_offset, usize stride,
                                             u32 count, bool allow_build,
                                             bool* preclamp_compute = nullptr);
    /// Before a BeginPass (@p open) opens its encoder: builds the shadows the
    /// indexed indirect draws that encoder will hold look up -- [from, end)
    /// through its EndPass and every following BeginPass that continues it
    /// (descriptors_continue), up to any other op or a draw that may write a
    /// buffer -- so building one does not split the encoder per draw.
    ///
    /// @p resume: an in-pass miss's draw, encoded before everything the scan
    /// covers. Its writes count against the draws after it. When it is a
    /// DrawRun record (in_run), the scan covers it and the rest of its run
    /// first, decoded from its own state, then [from, end).
    struct PreclampResume {
        const CsDraw* current{nullptr};
        bool in_run{false};
        const u8* next{nullptr};  ///< the run's next record
        const u8* end{nullptr};   ///< the run's end
        u32 left{0};              ///< records after the current one
    };
    void preclamp_pass(OpList::iterator from, OpList::iterator end,
                       const CsBeginPass* open,
                       const PreclampResume* resume = nullptr);
    /// encode_op_draw_run's position while it encodes a record: the next
    /// record, the run's end and how many follow. Valid while
    /// m_encode_run_active.
    const u8* m_encode_run_next{nullptr};
    const u8* m_encode_run_end{nullptr};
    u32 m_encode_run_left{0};
    bool m_encode_run_active{false};
    /// One indexed indirect record a preclamp scan builds alone (a run of
    /// one): a scan gathers them per argument buffer into one dispatch of
    /// the listed kernel, each with its own index limit.
    struct ListedClamp {
        void* args{nullptr};
        usize offset{0};
        u64 limit{0};
        u32 multiple{1};
    };
    void preclamp_listed(std::vector<ListedClamp>& records, bool& computing);
    /// The cached shadow for @p count records of @p args from @p args_offset
    /// at @p stride under @p limit / @p multiple; buffer null when none.
    ClampView find_clamp_shadow(void* args, u64 limit, u32 multiple,
                                usize args_offset, usize stride, u32 count,
                                bool count_hit);
    /// encode_draw: after @p draw's own lookup, stale every cached shadow
    /// whose argument buffer it may write (draw_may_write_buffer).
    void clamp_note_draw_writes(const CsDraw& draw);
    /// Argument buffers some unstaled cached shadow reads.
    std::vector<void*> m_clamp_cache_args;
    void clamp_note_args(void* args);
    /// Where the last preclamp_pass scan stopped in the list being encoded
    /// (ops before it are covered), valid while m_preclamp_end_valid.
    OpList::iterator m_preclamp_end{};
    /// Past the list's last op an index clamp may serve (plan_depth_free's
    /// walk finds it).
    OpList::difference_type m_clamp_ops_end{0};
    /// Past its last timestamp with work after it (likewise).
    OpList::difference_type m_timestamp_ops_end{0};
    bool m_preclamp_end_valid{false};
    /// The op encode_draws is encoding and its list's end, while it runs: an
    /// in-pass clamp miss preclamps the rest of the list from here at the
    /// boundary it opens anyway.
    OpList::iterator m_encode_cursor{};
    OpList::iterator m_encode_end{};
    bool m_encode_cursor_valid{false};
    /// VITREO_D3D12_PROFILE: "preclamp-stop:<op>" for the op a scan stopped at.
    [[nodiscard]] static const char* preclamp_stop_label(OpKind kind);
    /// Whether the segment a continuing BeginPass starts -- [from, end) up
    /// to the first op that would stop a preclamp scan -- holds an indexed
    /// indirect draw that would need a shadow. Such a segment past the last
    /// scan is preclamped at an encoder boundary of its own (once) instead
    /// of each of its draws closing the encoder for its own clamp.
    [[nodiscard]] bool segment_wants_preclamp(OpList::iterator from, OpList::iterator end,
                                              const CsBeginPass& open) const;
    /// Shadows built since the cache was last cleared, valid while
    /// m_clamp_epoch is unchanged (no op that may write a buffer since) and
    /// no draw that may write their argument buffer has been encoded since
    /// (clamp_note_draw_writes sets such an entry's epoch to 0).
    struct ClampShadow {
        void* args{nullptr};     ///< the guest argument MTLBuffer
        ClampView shadow;
        usize first{0};          ///< first byte in the source buffer
        usize stride{0};         ///< byte distance between source records
        u32 count{0};
        u64 limit{0};            ///< indices the binding holds
        u32 multiple{1};         ///< indices per primitive
        u64 epoch{0};
    };
    std::vector<ClampShadow> m_clamp_cache;
    /// Where the next lookup starts: shadows are built in draw order, so
    /// the next draw's is normally the one after the last hit.
    usize m_clamp_cache_next{0};
    struct ScatteredClampShadow {
        void* args{nullptr};
        ClampView shadow;
        u64 limit{0};
        u32 multiple{1};
        u64 epoch{0};
        std::vector<usize> offsets;
    };
    std::vector<ScatteredClampShadow> m_clamp_scattered;
    ClampView reserve_clamp_slab(void* native_cb, usize bytes);
    /// Set while shadows are built for a pass that declares what its vertex
    /// stages reach: the kernels then run as part of that vertex work
    /// (begin_vertex_compute), into buffers only the recorder's fences order.
    /// Tracked ones would make the kernels wait for passes that read another
    /// part of the same slab. Unset, they are compute work like any other.
    std::optional<MetalPassAccess> m_clamp_access;
    class ClampAccess;
    void begin_clamp_compute();
    bool preclamp_scattered(const CsDraw& draw, std::vector<usize> offsets,
                            bool& computing);
    u64 m_clamp_epoch{1};
    /// VITREO_D3D12_PROFILE: what last bumped m_clamp_epoch ("clamp-miss:*"
    /// labels), and whether a command-buffer change cleared the cache.
    const char* m_clamp_epoch_reason{"clamp-miss:stale:list-start"};
    bool m_clamp_cleared_by_cb{false};
    [[nodiscard]] static const char* clamp_miss_label(OpKind kind);
    /// Bump allocation remains live through logical list boundaries within
    /// this command buffer. The native completion handler recycles the slab.
    u64 m_clamp_command_buffer_serial{0};
    struct ClampSlab {
        void* buffer{nullptr};  ///< the newest lease's (not retained here)
        usize used{0};
    };
    std::array<ClampSlab, 2> m_clamp_slabs{};  ///< [1]: not hazard-tracked
    /// Leases (index_clamp.mm ClampLease) on every shadow buffer the cache
    /// names; the queue's use of each ends at clamp_arena_clear.
    std::vector<void*> m_clamp_leases;
    /// Keeps the cache across a command-buffer change by leasing its
    /// buffers to the new command buffer (clears it if that cannot be).
    void clamp_follow_command_buffer();
    void clamp_cache_clear();
    void clamp_arena_clear();
    /// delta-record: copy @p bytes (one DeltaDraw) into the recording's delta
    /// arena, extending the DrawRun at the stream's tail when it is the same
    /// pass's and the bytes fit its chunk. Caller holds m_mu.
    void append_delta_locked(const u8* bytes, usize size, u64 pass_id);
    void encode_begin_pass(const CsBeginPass& pass, u32 discard_colors,
                           bool discard_depth);
    /// What the vertex stages of @p pass wait for: where the GPU last wrote
    /// what they read. @p note: count it in the frame profile.
    [[nodiscard]] MetalPassAccess pass_access(const CsBeginPass& pass, bool note) const;
    /// What @p pass writes was last written by the open render encoder.
    void mark_pass_writes(const CsBeginPass& pass) const;
    /// Whether a vertex stage of @p next reads what a fragment stage of the
    /// open encoder may have written, after a barrier that orders them. All
    /// vertex stages of an encoder run before its fragment stages.
    [[nodiscard]] bool reads_open_pass_writes(const CsBeginPass& next) const;
    /// While one lives, the compute or blit work encoded writes what
    /// @p access names (null: anything), and those marks get its position.
    class MarkedWrites {
    public:
        MarkedWrites(MetalSubmitQueue& queue, const std::shared_ptr<const GpuAccess>& access);
        ~MarkedWrites();
        MarkedWrites(const MarkedWrites&) = delete;
        MarkedWrites& operator=(const MarkedWrites&) = delete;

    private:
        MetalCommandRecorder* m_recorder;
        const GpuAccess* m_access;
    };
    /// For work that writes nothing a shader can reach (a present's staging
    /// textures).
    [[nodiscard]] static const std::shared_ptr<const GpuAccess>& nothing_marked();
    /// One entry per BeginPass, in list order. A colour bit or the depth
    /// flag is set when a later pass in this list clears that attachment
    /// before any op reads it back from memory. A pass that resolves is
    /// never dropped: the resolve is the store.
    /// Marks each pass whose draws never touch depth or stencil
    /// (CsBeginPass::depth_free). Passes that would merge share one answer.
    void plan_depth_free(OpList& ops);
    /// Also applies discard markers (CsBeginPass::discard_only): it sets
    /// the load-discard fields of the pass each one reaches.
    void plan_store_elision(OpList& ops, std::vector<u32>& color_masks,
                            std::vector<char>& depth_flags);
    /// True while the compute encoder is kept for the next adjacent dispatch.
    bool encode_compute(const CsCompute& compute, const CsCompute* previous,
                        bool keep);
    /// A CopyBuffer/FillBuffer op of at most 64 KiB encoded as a dispatch in
    /// the open compute encoder (VITREO_METAL_FOLD_BLITS); false: not folded.
    bool fold_buffer_blit(const Op& op);
    void close_open_pass();
    /// Begin a new encoder for pass @p pass_id, which the encoder has met
    /// the BeginPass of and not yet the EndPass (m_live_passes), loading what
    /// its earlier encoder stored: every clear and discard of its descriptor
    /// dropped, its attachments, resolve and visibility slot kept (Reset
    /// visibility counts into a carry slot instead, see VisibilityCarry).
    /// @p fallback: the descriptor to use when the pass is not live (the
    /// open encoder's, for a pass that ended but was kept open for merging).
    /// False when there is neither or Metal gives no encoder.
    /// @p attach_depth: the new encoder attaches depth even if the pass was
    /// planned depth-free (a draw without a depth-free twin).
    bool reopen_pass(u64 pass_id, const CsBeginPass* fallback = nullptr,
                     bool attach_depth = false);
    /// m_live_passes bookkeeping, per BeginPass / EndPass op encoded, and
    /// at the end of a list (its ops are released after it).
    void note_live_begin(u64 pass_id, const CsBeginPass& begin);
    void note_live_end(u64 pass_id);
    void carry_live_passes();
    /// A submitted list's command buffers have completed: add its
    /// VisibilityCarry slots into their passes' slots, then publish @p gen.
    void list_completed(u64 gen);
    /// The counts of passes reopened in lists up to @p gen are final.
    void finish_visibility_carries(u64 gen);
    void retire_host_only_list(u64 gen);
    /// Whether the encoder left open by an ended pass can carry @p next as
    /// well: see m_open_pass_ended.
    [[nodiscard]] bool can_continue_pass(const CsBeginPass& next) const;
    /// An operation no attachment's contents can be seen through.
    [[nodiscard]] static bool reads_no_target(OpKind kind) noexcept;
    /// Fold the clear-only colour passes at the tail of m_recording into
    /// @p next as per-attachment load clears. Caller holds m_mu.
    void fold_trailing_clears_locked(CsBeginPass& next);
    /// VITREO_METAL_PASS_BREAK_DIAG: the first can_continue_pass condition
    /// @p next fails, as a static label ("continuable" when none does).
    [[nodiscard]] const char* pass_break_reason(const CsBeginPass& next) const;
    /// VITREO_METAL_PASS_BREAK_DIAG: count why the open render encoder is
    /// about to end ahead of @p op, and report the rates every 5 s.
    void note_pass_break(const Op& op);
    /// The counting half of note_pass_break: @p reason ended the open
    /// encoder (@p ended) or was a barrier kept inside it ("kept:...", which
    /// the frame profile does not count as a break).
    void note_pass_break_reason(const char* reason, bool ended);
    [[nodiscard]] const char* attachment_read_label(const CsDraw& draw) const;
    /// Whether @p draw, encoded into an encoder that already holds earlier
    /// passes, needs an encoder boundary before it.
    [[nodiscard]] bool draw_needs_own_encoder(const CsDraw& draw) const;
    void clear_attachment_memo() const;
    /// The same into a texture of @p pacer's, which shows it itself.
    void stage_for_pacer(MetalFramePacer& pacer, const Op& present);
    /// The gamma ramp the program set, applied from one texture to another in
    /// a compute encoder of its own.
    void encode_present_gamma(void* from, void* to, u32 width, u32 height);
    /// Copy what @p present shows into @p to, a texture of the presenter's.
    void copy_present_source(const Op& present, void* to);
    /// Count a present for VITREO_PRESENT_RATE, and report once a second.
    static void log_present_rate(const MetalSwapchain* swapchain);
    /// Selects (and if needed allocates) the staging pair for `chain`,
    /// leaving it in `m_staging_current`.
    bool ensure_staging(const MetalSwapchain* chain, void* src,
                        u32 width, u32 height);
    void flush_encoders();
    void note_encoder_closed();
    void signal_gpu_gen(u64 gen);

    void wait_until_idle_encode();
    void wait_until_present_idle();
    static void retain(void* object);
    static void release(void* object);
    static void release_draw(CsDraw& draw);
    static void release_begin(CsBeginPass& pass);
    static void release_compute(CsCompute& compute);
    static void release_op(Op& op);
    /// Symmetric to release_op, for a copy of an op that will be submitted
    /// again. Every field release_op releases must be retained here, or a second
    /// submission frees a resource the first still references.
    static void retain_op(Op& op);
    static void retain_draw(CsDraw& draw);
    static void retain_begin(CsBeginPass& pass);
    static void retain_compute(CsCompute& compute);
    /// The one place an op enters either the recording stream or a captured
    /// command list. Every record_* funnels through here, so a list captures
    /// every op kind rather than only the ones someone threaded a target through.
    void append(Op&& op, bool pool_shared_access = false);
    /// Whether a BeginPass / Draw / EndPass may be built directly in
    /// m_recording rather than through append(): see appends_in_place().
    [[nodiscard]] bool appends_in_place() const noexcept;
    /// append() for a blit op, fenced when it touches a self-aliased tiled
    /// resource (MetalTiled::self_aliased).
    void append_blit(Op&& op);
    /// Shared resources (metal_shared_resource.hpp): before an op joins the
    /// immediate stream, pull newer versions other processes published (not
    /// inside a render pass, which a blit would end), and mark the shared
    /// textures and buffers the op writes as owing a publication.
    static void note_shared_access(const Op& op);

    /// Present staging textures, PER SWAPCHAIN.
    ///
    /// Every swapchain in the process goes through this one queue. A program
    /// with a composited UI can have ~37 child windows of different sizes
    /// (138x198, 150x264, 102x100, 512x512), so one pair shared by all of them
    /// and keyed on (width, height, format) would allocate two private
    /// MTLTextures at almost every present, serialized on one worker.
    ///
    /// Keyed by swapchain, each surface's size is stable, so the pair is
    /// allocated once and reused. The queue stays single-threaded.
    struct PresentStaging {
        std::unique_ptr<MetalTexture> textures[2];
        u32 width{0};
        u32 height{0};
        u32 format{0};
        u32 slot{0};
        /// 1 while a deferred layer blit still owns this texture. Touched
        /// only under the swapchain's drawable lock. The next copy onto the
        /// slot waits until that blit's command buffer is committed.
        u8 held[2]{};
    };
    std::unordered_map<const MetalSwapchain*, PresentStaging> m_staging_by_chain;
    /// The entry `ensure_staging` selected for the present being encoded.
    PresentStaging* m_staging_current{nullptr};
    /// stage_present() gave the frame to the swap chain's pacer.
    bool m_present_paced{false};
    std::mutex m_mu;
    diagnostics::wait_trace::Condition<std::condition_variable> m_cv{
        diagnostics::wait_trace::Kind::MetalQueue};
    OpList m_recording;
    /// record_prologue_copy: copies that run before m_recording's ops, moved
    /// to the front of the list when it is submitted.
    OpList m_prologue;
    /// One recorded command list: its ops, the relocations of its relocated
    /// draws (in op order), and whether a splice moved ops out of it.
    /// A capture's push blocks (the draws' constant bytes), in chunks the
    /// capturing thread fills without a lock, and the token its draws hold
    /// their handles through. Shared: the list, and every list or lane block
    /// its ops went into, hold it until those ops are encoded.
    struct CaptureArena;
    struct CommandListStore {
        explicit CommandListStore(CommandListId value) : id(value) {}
        const CommandListId id;
        std::vector<Op> ops;
        std::vector<CaptureReloc> relocs;
        bool spliced{false};
        std::shared_ptr<CaptureArena> arena;
        /// Set once join_passes has run on `ops`.
        std::shared_ptr<const JoinedPasses> joined;
    };
    /// Stable recordings, also held by their backend list's access token.
    /// Guarded by m_lists_mutex, as their contents are where a caller has no
    /// access token: threads that translate lists make and drop them while
    /// others hold m_mu to record. Never held together with m_mu.
    std::mutex m_lists_mutex;
    std::unordered_map<CommandListId, std::shared_ptr<CommandListStore>>
        m_command_lists;
    CommandListId m_next_command_list{1};
    /// Emptied storage of lists that are gone, for the lists recorded next: a
    /// list grows to hundreds of kilobytes, by moving all it holds each time
    /// it doubles. Guarded by m_lists_mutex.
    static constexpr usize kMaxSpareLists = 64;
    static constexpr usize kMaxSpareOps = 32 * 1024;
    std::vector<std::vector<Op>> m_spare_ops;
    usize m_spare_op_capacity{0};
    /// Takes the storage of @p ops, whose references are released or moved
    /// away. Without m_lists_mutex held.
    void keep_op_storage(std::vector<Op>& ops);
    /// Where this thread's recorded operations go. Null means the immediate
    /// stream. A static member rather than a file-local because `Op` is private.
    static constinit thread_local std::vector<Op>* t_capture;
    static constinit thread_local CommandListId t_capture_id;
    /// Relocated capture: where this thread's relocations go (null: not
    /// relocating), the current draw's pending ones, the first failure, and
    /// the Draw ops captured.
    static constinit thread_local std::vector<CaptureReloc>* t_capture_relocs;
    static thread_local std::vector<CaptureReloc> t_pending_relocs;
    static constinit thread_local const char* t_relocate_failure;
    static constinit thread_local u32 t_relocated_draws;
    /// last_recorded_generation(). Written under m_mu where an op joins
    /// m_recording (note_recorded_locked), 0 where one is captured.
    static constinit thread_local u64 t_recorded_generation;
    void note_recorded_locked() noexcept {
        t_recorded_generation = m_submit_gen + 1;
    }
    /// Submitted lists the encode thread has not taken yet, oldest first,
    /// each with the generation submit() gave it. A queue rather than one
    /// slot: a D3D11 renderer flushes for query polls many times a frame, and
    /// with a single slot each flush waited for the worker to finish encoding
    /// the previous small list while the worker itself sat idle ~80% of the
    /// time.
    /// push-intern: one recording's push blocks, in fixed chunks. It belongs
    /// to the recording (m_recording_arena), moves with it into its
    /// PendingList, and goes back once the encode thread has encoded the
    /// list: the encoder copies a block where it binds it (setVertexBytes, or
    /// the recorder's constant slabs), so nothing reads the arena later. The
    /// chunks are recycled through m_free_push_chunks, under m_mu, so the
    /// recording takes a lock once a chunk rather than twice a draw.
    struct PushArena {
        static constexpr usize kChunkBytes = usize{256} << 10;
        std::vector<u8*> chunks;
        usize used{kChunkBytes};  ///< bytes used in chunks.back()
        /// The stage's (0 VS, 1 PS) previous block, for sharing.
        std::array<const u8*, 2> last{};
        std::array<u32, 2> last_size{};
        /// delta-record: the recording's DeltaDraws, in chunks of the same
        /// size (recycled with the push chunks); a DrawRun op never spans
        /// two chunks.
        std::vector<u8*> delta_chunks;
        usize delta_used{kChunkBytes};  ///< bytes used in delta_chunks.back()
        /// delta-record: handles the recording's DeltaDraws carry, one
        /// reference each, released by the encode thread once the list is
        /// encoded (outside m_mu) -- the point release_draw runs for a
        /// full draw.
        std::vector<void*> releases;
        /// Capture arenas the recording's spliced draws point into.
        std::vector<std::shared_ptr<void>> keep;
    };
    struct CaptureArena {
        static constexpr usize kChunkBytes = usize{64} << 10;
        using Chunks = RecyclingAllocator<u8>;
        std::shared_ptr<MetalDrawResources> resources;
        std::vector<u8*> chunks;
        usize used{kChunkBytes};
        std::array<const u8*, 2> last{};
        std::array<u32, 2> last_size{};
        CaptureArena() = default;
        CaptureArena(const CaptureArena&) = delete;
        CaptureArena& operator=(const CaptureArena&) = delete;
        ~CaptureArena() {
            for (u8* chunk : chunks) Chunks{}.deallocate(chunk, kChunkBytes);
        }
        /// The arenas of lists executed inside this one: their draws are here.
        std::vector<std::shared_ptr<CaptureArena>> executed;
    };
    /// The arena of the list this thread is capturing into.
    static constinit thread_local CaptureArena* t_capture_arena;
    /// Settle @p draw's pending push blocks into @p arena, or into its own
    /// vectors where a block is larger than a chunk. No lock: only the
    /// capturing thread writes its list's arena.
    static void settle_push_capture(CsDraw& draw, CaptureArena& arena);
    PushArena m_recording_arena;
    std::vector<u8*> m_free_push_chunks;
    static constexpr usize kMaxFreePushChunks = 64;
    /// A stable copy of @p size bytes at @p src for @p stage, in the
    /// recording's arena; null when a block cannot go there (larger than a
    /// chunk). Caller holds m_mu.
    [[nodiscard]] const u8* intern_push_locked(int stage, const u8* src,
                                               u32 size);
    /// Settle @p draw's pending push blocks into the recording's arena, or
    /// into its own vectors where that fails. Caller holds m_mu.
    void settle_push_locked(CsDraw& draw);
    /// Copy @p draw's pending push blocks into its own vectors.
    static void settle_push_into_vectors(CsDraw& draw);
    /// Give @p arena's chunks back for the next recording. Caller holds m_mu.
    void recycle_push_arena_locked(PushArena& arena) noexcept;

    /// pass-fold (slim_record.hpp), recording side, under m_mu, immediate
    /// stream only. The candidate is the pass recorded last while the stream
    /// still ends in its BeginPass, its draws and (once ended) its EndPass,
    /// with nothing else since that BeginPass. A BeginPass the encoder would
    /// continue in the candidate's encoder (can_continue_pass) reopens it:
    /// the EndPass is dropped and the candidate's id returned. Draws recorded
    /// into a reopened pass are checked against draw_needs_own_encoder's
    /// rules -- conservatively: any read of an attachment, depth included --
    /// and before one that may need a boundary the folded BeginPass is
    /// recorded again (after an EndPass), so from there the encoder sees and
    /// decides exactly the stream it would have seen without the fold. Any
    /// other op entering the stream inside a reopened pass is preceded by
    /// that same split (fold_settle_locked).
    struct FoldState {
        u64 pass_id{0};                      ///< 0: no candidate
        CsBeginPass* begin{nullptr};   ///< its BeginPass, in m_recording
        bool ended{false};                   ///< m_recording ends in its EndPass
        bool wrote{false};                   ///< a draw since `begin` writes memory
        bool reopened{false};                ///< a pass was folded in since `begin`
        CsBeginPass replaced{};              ///< the last pass folded in
        std::array<void*, 18> roots{};       ///< attachments and their parents
        u32 root_count{0};
        /// A draw since this encoder's load can write a colour attachment,
        /// or the load itself was a clear/discard. While false, sampling a
        /// colour attachment reads the same texels the attachment holds.
        bool color_dirty{false};
        /// pass-continue (delta_record.hpp): the candidate's EndPass is owed
        /// but not yet in m_recording (`ended` is set). The next pass folds
        /// into the candidate without it; anything else records it first
        /// (materialize_end_locked), so the stream is the one it would be.
        bool end_pending{false};
    };
    FoldState m_fold;
    /// What join_passes leaves for a list's submission: the fold state behind
    /// the list's last operation, the operation that is its `begin`, and what
    /// was joined, for the counters.
    struct JoinedPasses {
        FoldState tail;
        usize tail_begin{0};
        u64 folded{0};
        u64 split{0};
        u64 clears{0};
    };
    /// Queues that join closed lists, one for each thread doing so at once.
    /// Guarded by m_lists_mutex.
    std::vector<MetalSubmitQueue*> m_joiners;
    /// fold_draw_needs_split_locked: the roots of the textures and resident
    /// resources folds have classified, kept across folds (a table
    /// republished every draw carries the same textures draw after draw, and
    /// an uncached root is an associated-object lookup). Guarded by m_mu;
    /// flushed after each present and every kFoldRootsLists submissions,
    /// since every entry holds its handle.
    mutable HandleRootMemo m_fold_roots;
    mutable u64 m_fold_roots_present{0};
    mutable u64 m_fold_roots_gen{0};
    static constexpr u64 kFoldRootsLists = 256;
    /// pass-continue: record the candidate's owed EndPass, if any. Every
    /// path that adds to or reads the tail of m_recording calls it first,
    /// except the fold of the next pass into the candidate.
    void materialize_end_locked();
    /// pass-continue counters: EndPass ops never recorded (the next pass
    /// folded in) and recorded late.
    u64 m_ends_elided{0};
    u64 m_ends_materialized{0};
    /// delta-record, recording side, under m_mu: a token that changes
    /// whenever the stream's last recorded draw state stops being what a
    /// producer's last delta left it at -- a full Draw op joined the stream,
    /// or a command list was replayed into it -- and the producer that
    /// recorded the stream's last delta. A producer whose own chain token or
    /// identity differs records a keyframe.
    u64 m_delta_chain{1};
    const void* m_delta_producer{nullptr};
    DeltaCounters m_delta{};
    /// The delta chain breaks: the next DeltaDraw must be a keyframe.
    void break_delta_chain_locked() noexcept { ++m_delta_chain; }
    /// pass-fold and push-intern counters (see passes_folded()): plain, and
    /// written only by recording threads under m_mu, beside the state those
    /// threads already write per op.
    u64 m_passes_folded{0};
    /// Folds encode lanes made (process queue; see encode_block).
    std::atomic<u64> m_lane_passes_folded{0};
    u64 m_folds_split{0};
    u64 m_push_blocks_copied{0};
    u64 m_push_blocks_shared{0};
    u64 m_push_draws{0};
    /// Whether @p next would continue, in the encoder, the pass @p open
    /// began: can_continue_pass's descriptor rules, shared by both.
    [[nodiscard]] static bool descriptors_continue(const CsBeginPass& open,
                                                   const CsBeginPass& next);
    [[nodiscard]] bool fold_draw_needs_split_locked(const CsDraw& draw) const;
    /// Record the folded BeginPass again (after the candidate's EndPass when
    /// it has none yet), so the stream from here is the unfolded one.
    void fold_split_locked(bool end_first);
    /// Before an op other than the candidate's own draws and EndPass joins
    /// the stream: split a reopened, still open pass, and drop the candidate.
    void fold_settle_locked();
    void fold_reset_locked() noexcept;
    /// The in-place bodies of record_begin_pass / record_draw /
    /// record_end_pass, under m_mu; splice_captured feeds a captured list's
    /// passes through them. begin_pass_locked returns the stream's pass id;
    /// @p retained: the pass already holds its attachments. end_pass_locked
    /// returns false when the EndPass is owed, not recorded.
    u64 begin_pass_locked(CsBeginPass&& pass, bool retained);
    void draw_locked(OpPayload<CsDraw>&& payload, u64 pass_id);
    /// A resumed draw of the open candidate @p pass_id joins the stream: fold
    /// in the EndPass and the BeginPass it stands for.
    void resume_pass_locked(u64 pass_id);
    /// The candidate's attachments and the textures they are views of, for
    /// draw_needs_own_encoder.
    void fold_note_roots_locked();
    bool end_pass_locked(u64 pass_id);
    /// The pass @p pass_id is ending without a draw, its BeginPass the last
    /// op: when it only clears colours and so does the pass before it, that
    /// pass clears them too and this one is dropped.
    bool merge_clear_locked(u64 pass_id);

    struct PendingList {
        OpList ops;
        u64 gen{0};
        PushArena arena;
        /// A spliced command list for an encode lane (dispatch_block); its
        /// ops own their bytes, so it has no arena.
        bool is_block{false};
        std::vector<Op> block;
        std::shared_ptr<void> keep;  ///< the block's capture arena
        std::shared_ptr<SpliceWork> work;  ///< relocations the lane applies
    };
    std::deque<PendingList> m_pending;
    /// Spliced command lists are lists of their own (encode lanes), several
    /// per frame, so these bounds count more lists than one per flush.
    static constexpr usize kMaxPendingLists = 64;
    /// The recording holds a Present (set in append()).
    bool m_recording_has_present{false};
    /// Generations of the last kMaxPresentLatency lists that carried a
    /// Present, by present count. A Present waits while the one the frame
    /// latency back (graphics::g_present_frame_latency, Learn
    /// SetMaximumFrameLatency, default 3) has not retired.
    /// Below the command queue's own limit (metal_device.mm, 1024): past it
    /// Metal blocks the thread asking for a command buffer. A frame of a
    /// renderer that records on many deferred contexts is ~100 spliced lists,
    /// each its own command buffer, and lists still being encoded on the lanes
    /// count here: with 192 the CPU runs barely a frame ahead, so
    /// ExecuteCommandList waits while the GPU idles.
    static constexpr u64 kMaxListsInFlight = 768;
    static constexpr usize kMaxPresentLatency = 16;
    struct PresentGeneration {
        u64 gen{0};
        bool independent{false};
    };
    std::array<PresentGeneration, kMaxPresentLatency> m_present_gens{};
    u64 m_present_count{0};
    [[nodiscard]] bool submit_blocked_locked(bool present) const noexcept;
    bool m_encode_busy{false};
    u32 m_presents_inflight{0};
    u64 m_submit_gen{0};
    u64 m_gpu_gen{0};
    // Generations with nothing left to wait for of their own: those with no
    // native commands, and independent lists that completed before an earlier
    // generation. Each contiguous range retires with the generation before
    // it. In order. Protected by m_mu.
    struct RetiredRange { u64 first; u64 last; };
    std::deque<RetiredRange> m_retired_ranges;
    /// The newest generation of the shared stream the GPU has finished; every
    /// earlier one of that stream has finished too. m_gpu_gen is behind it
    /// while an earlier independent list is not. Under m_mu.
    u64 m_stream_done{0};
    /// @p gen has nothing left to wait for of its own.
    void add_retired_locked(u64 gen);
    /// Move m_gpu_gen up to the newest generation with all before it done.
    /// True when it moved.
    bool advance_gpu_gen_locked();
    std::thread m_thread;

    // Independent stream; under m_mu unless said otherwise.
    static constinit thread_local Work t_work;
    static constinit thread_local u32 t_unordered;
    /// The encoder, leaked with this queue; null until the first
    /// Work::Independent.
    MetalSubmitQueue* m_independent{nullptr};
    bool m_independent_failed{false};
    /// The process began to share resources: Work::Independent is Queue.
    std::atomic<bool> m_independent_ended{false};
    std::thread m_independent_thread;
    std::atomic<void*> m_independent_queue{nullptr};
    /// The recording is the independent stream's.
    bool m_recording_independent{false};
    /// The recording holds work no fence of the guest orders.
    bool m_recording_unordered{false};
    std::deque<PendingList> m_independent_pending;
    diagnostics::wait_trace::Condition<std::condition_variable> m_independent_cv{
        diagnostics::wait_trace::Kind::MetalQueue};
    bool m_independent_busy{false};
    /// Independent generations submitted and not completed, oldest first.
    std::deque<u64> m_independent_open;
    /// Those above m_gpu_gen, completed or not, oldest first.
    std::deque<u64> m_independent_gens;
    std::atomic<u64> m_independent_submitted{0};
    std::atomic<u64> m_independent_done{0};
    /// An event each source of unordered work signals behind it: the shared
    /// stream, the independent one, and command buffers committed apart
    /// (commit_unordered). A list waits for the newest value of the other
    /// sources when it is submitted, so only for what was submitted before.
    struct OrderEvent {
        void* event{nullptr};  ///< id<MTLSharedEvent>
        u64 value{0};          ///< newest value a submission signals
        u64 passed{0};         ///< newest value known signalled
    };
    OrderEvent m_stream_order;
    OrderEvent m_independent_order;
    /// commit_unordered: values are signalled in commit order. Under m_apart_mu.
    std::mutex m_apart_mu;
    OrderEvent m_apart_order;
    std::atomic<u64> m_apart_value{0};
    u64 m_apart_passed{0};
    /// The command queue an encoder of its own encodes into; null: the
    /// device's.
    void* m_native_queue{nullptr};
    [[nodiscard]] void* native_queue() const;
    /// The event an encoder with a queue of its own orders sparse resources
    /// on (OpKind::TiledBarrier): MetalTiled's is signalled in the order of
    /// the device's queue.
    OrderEvent m_barrier;

    /// Before an operation joins the recording: it is the calling thread's
    /// stream's, @p lock (m_mu) given up meanwhile if another one's has to be
    /// submitted first.
    void join_work_locked(std::unique_lock<std::mutex>& lock) {
        if (m_independent != nullptr) [[unlikely]] join_work(lock);
    }
    void join_work(std::unique_lock<std::mutex>& lock);
    void select_recording(std::unique_lock<std::mutex>& lock, bool independent);
    /// Create the encoder, its queue and its thread. False: there is none.
    [[nodiscard]] bool start_independent();
    void independent_main();
    /// The recording about to be submitted waits for the unordered work of
    /// the other sources, and signals its own.
    void order_recording_locked();
    [[nodiscard]] static bool order_pending(OrderEvent& order);
    void push_order_op_locked(bool wait, const OrderEvent& order);
    void independent_completed(u64 gen);
    [[nodiscard]] bool encoders_idle_locked() const noexcept {
        return m_pending.empty() && !m_encode_busy && m_independent_pending.empty() &&
               !m_independent_busy;
    }
    std::atomic<bool> m_running{true};
    /// Guest-side id of the most recently recorded BeginPass. 0 is none.
    /// Atomic: a thread capturing a command list takes ids without m_mu, so
    /// it never waits behind a splice holding the lock.
    std::atomic<u64> m_record_pass_id{0};
    /// The next pass id (never 0).
    [[nodiscard]] u64 next_record_pass_id() noexcept {
        // A lane's passes take ids from the process queue, so they never
        // equal an id a captured op still carries.
        // Ids are only compared for equality, so each thread takes them in
        // blocks: with one shared counter, eight deferred contexts that record
        // a pass per draw spend ~1.5% of their translation time on its cache line.
        std::atomic<u64>& counter =
            m_lane ? instance().m_record_pass_id : m_record_pass_id;
        struct Block {
            const std::atomic<u64>* counter{nullptr};
            u64 next{0};
            u64 end{0};
        };
        static thread_local Block block;
        constexpr u64 kBlock = 256;
        if (block.counter != &counter || block.next >= block.end) {
            const u64 first = counter.fetch_add(kBlock, std::memory_order_relaxed);
            block = Block{&counter, first + 1, first + 1 + kBlock};
        }
        u64 id = block.next++;
        if (id == 0) id = block.next++;  // 0 means "no pass"; skip a wrap
        return id;
    }

    // Cache-line groups (128-byte lines on Apple silicon). Recording threads
    // write their state per op under m_mu (above); the encode thread writes
    // its encoder state per op with no lock (the group below); and every
    // recording thread reads the generation copies per buffer bind. Each
    // group starts a line of its own, so neither thread's per-op stores
    // move a line the other is using, and a bind's read stays a hit.

    /// Lock-free copies of m_submit_gen / m_gpu_gen, stored wherever those
    /// change (under m_mu): once per submission and per completion.
    /// recording_generation() runs for every buffer a draw binds
    /// (MetalBuffer::note_gpu_bind); taking m_mu there, against the encode
    /// thread, costs ~1.5% of the render thread.
    alignas(128) std::atomic<u64> m_submit_gen_published{0};
    std::atomic<u64> m_gpu_gen_published{0};

    // The encode thread's own state: nothing else touches it, except the
    // monotonic counters tests and diagnostics read.
    alignas(128) std::unique_ptr<MetalCommandRecorder> m_recorder;
    /// This queue is an encode lane (LaneTag): it never commits mid-list
    /// (its one command buffer holds its place on the Metal queue) and takes
    /// pass ids from the process queue.
    bool m_lane{false};
    /// The encode lanes (process queue only; created on first use, leaked
    /// with the queue).
    LanePool* m_lane_pool{nullptr};
    u32 m_encoders_since_commit{0};
    bool m_list_committed{false};
    /// Worker-side id of the pass whose encoder is currently open. 0 is none.
    u64 m_open_pass{0};
    /// Consecutive passes share one Metal render encoder.
    ///
    /// The D3D11 frontend records one pass per draw, and every pass loads and
    /// stores all of its attachments. On a tile-based GPU that is a full
    /// read and write of every render target per draw: at 2560x1440 with five
    /// G-buffer targets it is most of the frame's GPU time
    /// (VITREO_GPU_PROFILE: ~15,000 passes/s, one draw each). So an EndPass
    /// leaves the encoder open (m_open_pass_ended), and a following BeginPass
    /// with the same attachments and nothing to clear or resolve continues
    /// in it. Every other op already closes the open pass.
    ///
    /// Two things Metal does not order inside one encoder, while separate
    /// encoders are ordered: shader writes (UAVs, counters, statistics) from
    /// one draw against another draw's reads, and an attachment being read
    /// through a texture while it is attached. A draw that does either, in an
    /// encoder that already holds an earlier pass, gets a fresh encoder
    /// (loading what the earlier one stored), and no later pass joins an
    /// encoder that has had a writing draw. VITREO_METAL_PASS_MERGE=0 turns
    /// merging off.
    bool m_open_pass_ended{false};
    /// An ordering or attachment barrier was encoded since the last dispatch
    /// of the open compute batch: the next dispatch waits for the earlier
    /// ones (a concurrent encoder does not order them itself).
    bool m_compute_barrier_pending{false};
    /// The pass id of the discard marker (CsBeginPass::discard_only) the
    /// encoder skipped last, so its EndPass is skipped too.
    u64 m_skipped_discard_pass{0};
    /// The open encoder holds more than one pass.
    bool m_open_pass_merged{false};
    /// A draw in the open encoder writes shader-visible memory.
    bool m_open_pass_wrote{false};
    /// The UAV buffers and textures that write named. The next draw barriers
    /// these, not every texture in the pass. Empty while a write could not
    /// be named: the next order uses the scope barrier.
    static constexpr u32 kOpenUavSlots = 32;
    std::array<void*, kOpenUavSlots> m_open_uavs{};
    u32 m_open_uav_count{0};
    /// The open encoder's depth/stencil attachment may differ from its
    /// texture in memory: its first pass cleared or discarded depth/stencil,
    /// or a draw since the encoder began could write them. While clear,
    /// sampling the attached depth texture reads exactly what the attachment
    /// holds (D3D11 allows that only through a read-only depth-stencil view),
    /// so such a draw needs no encoder boundary.
    bool m_open_depth_dirty{false};
    /// The open encoder was begun without its pass's depth-stencil
    /// attachment (CsBeginPass::depth_free): draws bind depth-free twins.
    bool m_open_depth_free{false};
    /// Encoders begun depth-free / passes planned depth-free, for the
    /// profile line (plan_depth_free).
    std::atomic<u64> m_depth_free_encoders{0};
    std::atomic<u64> m_depth_free_fallbacks{0};
    std::atomic<u64> m_depth_free_planned{0};
    std::atomic<u64> m_depth_passes_planned{0};
    /// The same for the stencil plane of that attachment. Depth and stencil
    /// are separate planes with their own load and store: a stencil write
    /// leaves every depth texel in memory current, and a depth write every
    /// stencil texel. Draws that read depth (decals, lights, translucency) may
    /// keep a stencil test that writes, through a view that is read-only for
    /// depth alone; one shared bit would make each of them restart the next.
    bool m_open_stencil_dirty{false};
    /// Same rule as depth, for colour. A clear or discard at begin, or a
    /// draw with writes_color since, means a texture sample of a colour
    /// attachment would miss tile writes. While false, that sample stays
    /// in the encoder.
    bool m_open_color_dirty{false};
    /// The descriptor the open encoder was, or would be re-, begun with.
    /// Points into the op list being encoded; reset with the encoder.
    const CsBeginPass* m_open_begin{nullptr};
    /// delta-record: the full draw state the DrawRuns of the list being
    /// encoded have built so far; invalid until the list's first keyframe and
    /// after any full Draw op.
    CsDraw m_delta_state;
    bool m_delta_valid{false};
    /// Attachment textures of the open encoder and their parent textures,
    /// filled when a pass first joins it.
    std::array<void*, 18> m_open_attachment_roots{};
    u32 m_open_attachment_root_count{0};
    /// Proven non-hazards for this encoder and its exact colour/depth dirty
    /// state. Retained independently: direct replay releases each draw after
    /// encoding, so raw addresses alone cannot establish object identity.
    mutable std::unordered_set<void*> m_attachment_memo;
    mutable u8 m_attachment_memo_dirty{0};
    std::atomic<u64> m_passes_continued{0};
    std::atomic<u64> m_passes_restarted{0};
    /// The passes whose BeginPass the encoder has met and whose EndPass it
    /// has not: a draw of one whose encoder is not open reopens it
    /// (reopen_pass). Another thread's submit between a pass's BeginPass
    /// and its draw puts the two in different lists, and an op recorded by
    /// another thread in between closes the pass's encoder; the draw used
    /// to be dropped either way. `begin` points into the list being
    /// encoded; a pass still live when its list ends keeps a retained copy
    /// in `owned` instead (carry_live_passes). Usually empty or one entry.
    struct LivePass {
        u64 pass_id{0};
        const CsBeginPass* begin{nullptr};
        std::unique_ptr<CsBeginPass> owned;
    };
    std::vector<LivePass> m_live_passes;
    /// The retained, load-only descriptor a reopened pass's encoder was
    /// begun with: m_open_begin points at it. Released with that encoder.
    std::unique_ptr<CsBeginPass> m_open_begin_owned;
    /// Reset visibility (before macOS 26 there is no MTLVisibilityResultTypeAccumulate:
    /// an encoder REPLACES the value at each offset it counts into) cannot
    /// continue a pass's count in a second encoder at the same offset. A
    /// reopened counting pass counts into a carry slot of its own, which is
    /// added into the pass's slot when its list's command buffers have
    /// completed -- before the list's generation is published, so a reader
    /// waiting for it sees the sum.
    struct VisibilityCarry {
        void* carry{nullptr};   ///< id<MTLBuffer>, 8 bytes Shared, retained
        void* target{nullptr};  ///< the pass's visibility buffer, retained
        usize offset{0};        ///< the pass's slot in `target`
    };
    static void complete_visibility_carries(std::vector<VisibilityCarry> carries);
    /// The list being encoded's carries (encode thread only).
    std::vector<VisibilityCarry> m_list_carries;
    /// Handed to list_completed, by generation.
    std::mutex m_carry_mu;
    std::vector<std::pair<u64, std::vector<VisibilityCarry>>> m_carries;
    std::atomic<u32> m_carry_lists{0};
    std::atomic<u64> m_draws_reopened{0};
    std::atomic<u64> m_draws_dropped{0};
    /// Counted per list in encode_draws, published once at its end.
    std::atomic<u64> m_begin_passes_encoded{0};
    std::atomic<u64> m_end_passes_encoded{0};

    /// Written by recording threads under m_mu, once per folded clear: kept
    /// off the encode thread's lines.
    alignas(128) std::atomic<u64> m_clears_folded{0};
    std::atomic<u64> m_stores_elided{0};
    /// Attachments loaded DontCare because a discard marker reached them.
    std::atomic<u64> m_loads_discarded{0};
    std::atomic<u64> m_concurrent_compute_encoders{0};
    std::atomic<u64> m_dispatch_barriers{0};
    std::atomic<u64> m_folded_blits{0};
};

} // namespace vitreo::graphics
