// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_device.hpp
/// @brief Metal GPU device singleton wrapper

#include <vitreo/common.hpp>
#include "graphics/contracts/backend_device.hpp"
#include "core/memory/host_memory_floor.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

// Forward-declare Metal/QuartzCore types to keep the header C++-friendly.
// Implementation files (.mm) include the real Metal headers.
#ifdef __OBJC__
@protocol MTLDevice;
@protocol MTLCommandQueue;
#else
using MTLDevice = void;
using MTLCommandQueue = void;
#endif

namespace vitreo::graphics {

class MetalBackendTexture2D;
/// A tiled texture's residency companion format and the 8-byte pattern that
/// reads 1.0 in it (metal_backend_texture_2d.mm).
[[nodiscard]] bool metal_residency_format(PixelFormat format,
                                          PixelFormat& companion, u64& pattern);

/// Singleton wrapper around MTLDevice and MTLCommandQueue.
/// Provides GPU capability queries used by all frontends.
class MetalDevice final : public GraphicsBackendDevice {
public:
    /// Get the singleton instance (created on first call).
    static MetalDevice& instance();
    [[nodiscard]] std::unique_ptr<BackendImmediateExecution>
    begin_immediate_execution() override;

    // -- Device accessors (Objective-C callers cast to id<MTLDevice>) --------
    void* device_ptr() const;          // Returns id<MTLDevice> as void*
    void* command_queue_ptr() const;   // Returns id<MTLCommandQueue> as void*
    [[nodiscard]] bool available() const noexcept override {
        return m_device != nullptr && m_command_queue != nullptr;
    }
    [[nodiscard]] bool supports_texture_sample_count(
        unsigned count) const override;
    [[nodiscard]] bool supports_float32_filtering() const override;
    [[nodiscard]] bool supports_float32_multisample_resolve() const override;
    [[nodiscard]] u64 max_buffer_length() const override;
    [[nodiscard]] u32 max_threadgroup_memory_length() const override;
    [[nodiscard]] bool supports_framebuffer_fetch() const override;
    [[nodiscard]] bool supports_programmable_sample_positions() const override;
    [[nodiscard]] bool supports_shader_stencil_export() const override;
    [[nodiscard]] bool has_unified_memory() const override;
    [[nodiscard]] bool supports_debug_markers() const override {
        return available();
    }
    void push_debug_group(const std::string& label) override;
    void pop_debug_group() override;
    void insert_debug_signpost(const std::string& label) override;
    [[nodiscard]] bool supports_tiled_resources() const override;
    [[nodiscard]] bool tiled_texture_tile_shape(PixelFormat format,
                                                unsigned samples,
                                                unsigned& width,
                                                unsigned& height) const override;
    [[nodiscard]] std::unique_ptr<BackendTilePool> create_tile_pool() override;
    [[nodiscard]] bool tiled_texture_layout(
        const BackendTexture2D* texture, BackendTiledLayout& layout) override;
    [[nodiscard]] bool update_tile_mappings(BackendTexture2D* texture,
                                            BackendTilePool* pool,
                                            const BackendTileMapping* mappings,
                                            usize count,
                                            bool self_aliased) override;
    [[nodiscard]] bool update_tile_mappings(BackendBuffer* buffer,
                                            BackendTilePool* pool,
                                            const BackendTileMapping* mappings,
                                            usize count,
                                            bool self_aliased) override;
    [[nodiscard]] bool tiled_resource_barrier() override;
    void attachment_barrier(BackendTexture2D* texture = nullptr) override;
    /// VITREO_METAL_PRECISE_ATTACHMENT_BARRIERS: scoped to the texture's
    /// identity (GraphicsBackendDevice::attachment_transition).
    void attachment_transition(BackendTexture2D* texture) override;
    [[nodiscard]] bool precise_attachment_transitions() const override;
    /// metal_residency.mm: MetalSubmitQueue::record_ordering_barrier.
    void ordering_barrier() override;
    void ordering_barrier_fragment() override;
    void stage_barrier(u32 before, u32 after) override;
    /// Give a tiled texture created with residency_companion its companion
    /// (metal_backend_texture_2d.mm), or none when the backend cannot
    /// match its tile grid.
    void attach_residency_companion(MetalBackendTexture2D& texture);
    [[nodiscard]] bool copy_texture_buffer_region(
        BackendTexture2D* texture, unsigned level, unsigned slice, unsigned x,
        unsigned y, unsigned width, unsigned height, BackendBuffer* buffer,
        u64 offset, u64 row_pitch, bool to_texture) override;
    [[nodiscard]] bool copy_texture_plane_buffer_region(
        BackendTexture2D* texture, bool stencil_plane, unsigned level,
        unsigned slice, unsigned x, unsigned y, unsigned width, unsigned height,
        BackendBuffer* buffer, u64 offset, u64 row_pitch,
        bool to_texture) override;
    [[nodiscard]] bool copy_texture_3d_buffer_region(
        BackendTexture3D* texture, unsigned level, unsigned x, unsigned y,
        unsigned z, unsigned width, unsigned height, unsigned depth,
        BackendBuffer* buffer, u64 offset, u64 row_pitch, u64 slice_pitch,
        bool to_texture) override;
    [[nodiscard]] bool supports_command_lists() const noexcept override;
    [[nodiscard]] std::unique_ptr<BackendCommandList> create_command_list()
        override;
    [[nodiscard]] bool submit_command_list(BackendCommandList* list) override;
    [[nodiscard]] bool submit_command_list_once(BackendCommandList* list) override;
    [[nodiscard]] bool supports_relocated_capture() const noexcept override;
    [[nodiscard]] bool can_splice_command_list() const noexcept override;
    [[nodiscard]] bool splice_command_list(BackendCommandList* list,
                                           usize begin, usize end) override;
    [[nodiscard]] bool supports_fences() const noexcept override;
    [[nodiscard]] std::unique_ptr<BackendFence> create_fence(
        u64 initial_value) override;
    [[nodiscard]] bool supports_descriptor_tables() const noexcept override;
    [[nodiscard]] bool requires_buffer_atomic_lowering() const noexcept override;
    [[nodiscard]] std::unique_ptr<BackendDescriptorTable>
    create_descriptor_table(const BackendDescriptorTableDesc& desc) override;
    [[nodiscard]] std::unique_ptr<BackendSamplerState>
    create_sampler_state(const BackendSamplerDesc& desc) override;
    [[nodiscard]] u64 sampler_word(const BackendSamplerDesc& desc) override;
    [[nodiscard]] std::unique_ptr<BackendDepthStencilState>
    create_depth_stencil_state(const BackendDepthStencilDesc& desc) override;
    [[nodiscard]] std::string backend_device_name() const override {
        return m_device_name;
    }
    [[nodiscard]] void* native_device() const noexcept override {
        return m_device;
    }
    [[nodiscard]] void* native_command_queue() const noexcept override {
        return m_command_queue;
    }
    /// metal_raytracing.mm (null without MTLDevice.supportsRaytracing).
    [[nodiscard]] BackendRaytracing* raytracing() noexcept override;
    [[nodiscard]] std::unique_ptr<BackendBuffer>
    create_buffer(const BackendBufferDesc& desc,
                  const void* initial_data) override;
    [[nodiscard]] std::unique_ptr<BackendTexture2D>
    create_texture_2d(const BackendTexture2DDesc& desc,
                      const void* initial_data,
                      unsigned initial_row_pitch) override;
    [[nodiscard]] std::unique_ptr<BackendTexture2D>
    create_linear_texture_2d(const BackendTexture2DDesc& desc, BackendHeap& heap,
                             u64 offset, u64 row_pitch) override;
    [[nodiscard]] std::unique_ptr<BackendTexture2D>
    create_texture_2d_over_surface(const BackendTexture2DDesc& desc, void* native_surface,
                                   std::shared_ptr<const void> keep_alive) override;
    [[nodiscard]] std::unique_ptr<BackendTexture3D>
    create_texture_3d(const BackendTexture3DDesc& desc,
                      const void* initial_data, unsigned initial_row_pitch,
                      unsigned initial_slice_pitch) override;
    [[nodiscard]] u32 simd_group_width() const override;
    [[nodiscard]] bool supports_raster_order_groups() const override;
    [[nodiscard]] bool supports_read_write_texture_tier2() const override;
    [[nodiscard]] bool texture_bounds_match_d3d() const override;
    [[nodiscard]] bool supports_placement_heaps() const noexcept override;
    [[nodiscard]] usize typed_buffer_offset_alignment() const noexcept override {
        return m_typed_buffer_alignment;
    }
    [[nodiscard]] std::unique_ptr<BackendHeap> create_heap(
        const BackendHeapDesc& desc) override;
    [[nodiscard]] bool heap_texture_placement(
        const BackendTexture2DDesc& desc, u64& size,
        u64& alignment,
        BackendHeapStorage storage = BackendHeapStorage::Private) override;
    [[nodiscard]] bool heap_texture_placement(
        const BackendTexture3DDesc& desc, u64& size,
        u64& alignment,
        BackendHeapStorage storage = BackendHeapStorage::Private) override;
    [[nodiscard]] std::unique_ptr<BackendTextureBuffer>
    create_texture_buffer(const BackendBuffer& buffer, PixelFormat pixel_format,
                          u64 first_element, unsigned num_elements,
                          bool shader_write = false) override;
    [[nodiscard]] std::unique_ptr<BackendTextureBuffer>
    create_mapped_texture_buffer(const BackendBuffer& buffer,
                                 PixelFormat pixel_format, u64 first_element,
                                 unsigned num_elements,
                                 u16 component_mapping) override;
    [[nodiscard]] std::unique_ptr<BackendTexture2D>
    open_shared_texture_2d(u64 handle) override;
    [[nodiscard]] bool supports_shared_texture_2d(
        PixelFormat format) const noexcept override;
    [[nodiscard]] std::shared_ptr<void> retain_shared_texture(
        u64 handle) override;
    [[nodiscard]] bool supports_shared_texture(
        PixelFormat format) const noexcept override;
    [[nodiscard]] bool supports_extended_sharing() const noexcept override {
        return m_device != nullptr;
    }
    [[nodiscard]] std::shared_ptr<BackendSharedMemory> create_shared_memory(
        usize bytes, std::vector<u8> metadata) override;
    [[nodiscard]] SharedOpening open_shared_resource(u64 handle) override;
    [[nodiscard]] std::shared_ptr<GpuCompletion> publish_shared_writes()
        override;
    void acquire_shared_writes() override;
    [[nodiscard]] bool copy_texture_to_shared_memory(
        const BackendTextureLocation& src, unsigned width, unsigned height,
        unsigned depth, BackendSharedMemory& dst, usize offset,
        usize row_pitch, usize image_pitch) override;
    [[nodiscard]] bool copy_shared_memory_to_texture(
        BackendSharedMemory& src, usize offset, usize row_pitch,
        usize image_pitch, const BackendTextureLocation& dst, unsigned width,
        unsigned height, unsigned depth) override;
    [[nodiscard]] std::unique_ptr<BackendSwapChain>
    create_swap_chain(const BackendSwapChainDesc& desc) override;
    [[nodiscard]] std::unique_ptr<BackendPipeline>
    create_pipeline(const BackendPipelineDesc& desc) override;
    void prefetch_shader(const std::string& msl,
                         const std::string& entry_point,
                         BackendMathMode math_mode,
                         bool preserve_invariance) override;
    void precompile_pipeline_functions(const BackendPipelineDesc& desc) override;
    [[nodiscard]] std::unique_ptr<BackendComputePipeline>
    create_compute_pipeline(const BackendComputePipelineDesc& desc) override;
    [[nodiscard]] bool supports_mesh_pipelines() const noexcept override {
        return m_mesh_shaders;
    }
    [[nodiscard]] std::unique_ptr<BackendPipeline>
    create_mesh_pipeline(const BackendMeshPipelineDesc& desc) override;
    [[nodiscard]] std::unique_ptr<BackendRenderPass>
    create_render_pass_standalone(const BackendRenderPassDesc& desc) override;
    [[nodiscard]] bool dispatch(const BackendDispatchCall& call) override;
    [[nodiscard]] bool supports_ordered_workgroups() const noexcept override {
        return true;
    }
    [[nodiscard]] bool copy_buffer(BackendBuffer* dst,
                                   const BackendBuffer* src) override;
    [[nodiscard]] bool copy_buffer_region(BackendBuffer* dst, u64 dst_offset,
                                          const BackendBuffer* src,
                                          u64 src_offset,
                                          u64 bytes) override;
    [[nodiscard]] bool fill_buffer_region(BackendBuffer* dst, u64 offset,
                                          u64 bytes, u8 value) override;
    [[nodiscard]] bool copy_buffer_texture_row(BackendBuffer* buffer,
                                               u64 offset,
                                               BackendTexture2D* texture,
                                               unsigned width,
                                               bool to_texture) override;
    [[nodiscard]] bool copy_texture_2d(BackendTexture2D* dst,
                                       const BackendTexture2D* src) override;
    [[nodiscard]] bool resolve_texture_2d(
        BackendTexture2D* dst, unsigned dst_mip, unsigned dst_slice,
        const BackendTexture2D* src, unsigned src_mip,
        unsigned src_slice, PixelFormat resolve_format) override;
    [[nodiscard]] bool resolve_depth_stencil_2d(
        BackendTexture2D* dst, unsigned dst_mip, unsigned dst_slice,
        const BackendTexture2D* src, unsigned src_mip, unsigned src_slice,
        bool stencil) override;
    [[nodiscard]] bool copy_texture_2d_region(
        BackendTexture2D* dst, unsigned dst_x, unsigned dst_y,
        const BackendTexture2D* src, unsigned src_x, unsigned src_y,
        unsigned width, unsigned height, unsigned dst_mip = 0,
        unsigned dst_slice = 0, unsigned src_mip = 0,
        unsigned src_slice = 0) override;
    [[nodiscard]] bool stretch_texture_2d_region(
        BackendTexture2D* dst, unsigned dst_x, unsigned dst_y,
        unsigned dst_width, unsigned dst_height, const BackendTexture2D* src,
        unsigned src_x, unsigned src_y, unsigned src_width,
        unsigned src_height, BackendFilter filter, unsigned dst_slice = 0,
        unsigned src_slice = 0) override;
    [[nodiscard]] bool copy_texture_elements(
        const BackendTextureLocation& dst, const BackendTextureLocation& src,
        unsigned width, unsigned height, unsigned depth) override;
    /// metal_video_convert.mm (the Video Processor MFT's D3D11 mode).
    [[nodiscard]] bool convert_video_planes(const VideoConvertDesc& desc) override;
    [[nodiscard]] bool generate_mips(BackendTexture2D* texture) override;
    [[nodiscard]] bool generate_mips_window(BackendTexture2D* texture,
                                            unsigned first_mip,
                                            unsigned mip_count,
                                            unsigned first_slice,
                                            unsigned slice_count) override;
    [[nodiscard]] bool generate_mips(BackendTexture3D* texture) override;
    [[nodiscard]] bool copy_texture_3d(BackendTexture3D* dst,
                                       const BackendTexture3D* src) override;
    void flush() override;
    [[nodiscard]] bool wants_early_submit() const override;
    [[nodiscard]] QueueWork set_queue_work(QueueWork work) override;
    void join_independent_work() override;
    [[nodiscard]] std::shared_ptr<GpuCompletion> flush_completion() override;
    [[nodiscard]] std::shared_ptr<GpuCompletion> flush_pollable_completion() override {
        return flush_completion();
    }
    [[nodiscard]] std::shared_ptr<GpuTimestamp> record_timestamp() override;
    [[nodiscard]] bool supports_timestamps() const override { return available(); }
    [[nodiscard]] std::shared_ptr<GpuOcclusionCounter>
    create_occlusion_counter() override;
    /// Tests only: called on the recording thread around the BeginPass of a
    /// render pass that counts into a GpuOcclusionCounter -- @p after false
    /// just before the BeginPass is recorded, true just after it and before
    /// the counter takes its generation -- so a test can make another thread
    /// submit at exactly those points. nullptr: none. Change it only while no
    /// pass is being created.
    using OcclusionPassHook = void (*)(bool after, void* context);
    static void set_occlusion_pass_hook_for_test(OcclusionPassHook hook,
                                                 void* context) noexcept;
    /// Tests only: passes bound to an occlusion counter from now on count
    /// without MTLVisibilityResultTypeAccumulate -- a slot per pass, the
    /// path before macOS 26 -- on any macOS. Change it only while no pass is being
    /// created.
    static void set_occlusion_reset_visibility_for_test(bool reset) noexcept;
    /// Tests only: the occlusion visibility pool's slots -- all it has
    /// allocated, free now, queued to retire with a generation, and given up
    /// for good (released by a captured pass whose counter was not retired:
    /// GpuOcclusionCounter::retire_completed).
    struct VisibilitySlotsForTest {
        u64 total{0}, free{0}, retiring{0}, abandoned{0};
    };
    [[nodiscard]] static VisibilitySlotsForTest visibility_slots_for_test();
    /// Tests only (relocated capture): the storage @p buffer publishes now
    /// -- through MetalBuffer::handle(), which may move it or pin a pool
    /// slice, exactly as a bind does --, the highest generation stamped on
    /// that storage (MetalBuffer::storage_gen_for_test), and a bind's stamp
    /// for the recording being built (note_gpu_bind).
    [[nodiscard]] static void* buffer_storage_for_test(
        const BackendBuffer& buffer);
    [[nodiscard]] static u64 buffer_storage_gen_for_test(
        const BackendBuffer& buffer);
    static void note_buffer_bind_for_test(const BackendBuffer& buffer);
    [[nodiscard]] u64 recording_generation() override;
    [[nodiscard]] u64 last_recorded_generation() override;
    [[nodiscard]] BackendDrawEncodeCounts draw_encode_counts() const override;
    [[nodiscard]] bool generation_complete(u64 generation) override;
    [[nodiscard]] bool wait_generation(u64 generation) override;
    [[nodiscard]] bool wait_idle() override;
    void set_present_gamma_ramp(const u16* rgb_256x3) override;
    [[nodiscard]] bool present_gamma_active() const noexcept;
    [[nodiscard]] void* present_gamma_lut() const noexcept;
    [[nodiscard]] void* present_gamma_compute_pso() const noexcept;
    /// The texel-fill kernels behind BackendTexture{2D,3D}::fill_texels:
    /// `volume` selects the texture3d form over texture2d_array. Built once;
    /// null if Metal refused them.
    [[nodiscard]] void* fill_texels_pipeline(bool volume);
    /// The typed fill kernels (fill_typed_*): the texel written through a
    /// view of the texture's own format as float4 (0), uint4 (1) or int4 (2)
    /// channel values (TypedFillKind). Same library as fill_texels.
    [[nodiscard]] void* fill_typed_pipeline(bool volume, unsigned kind);

    // -- Capability queries --------------------------------------------------
    [[nodiscard]] bool query_video_memory(BackendVideoMemoryInfo& info) const noexcept override;
    /// This device's allocation against Metal's recommended working set.
    [[nodiscard]] memory::GpuWorkingSet gpu_working_set() const noexcept;
    u32 max_texture_size() const override { return m_max_texture_size; }
    u64 max_buffer_size() const        { return m_max_buffer_size; }
    [[nodiscard]] u64 recommended_working_set_size() const noexcept override {
        return m_recommended_working_set_size;
    }
    u32 max_threads_per_threadgroup() const { return m_max_threads; }
    bool supports_mesh_shaders() const { return m_mesh_shaders; }
    bool supports_argument_buffers_tier2() const { return m_arg_buf_tier2; }
    bool supports_32bit_msaa() const   { return m_msaa_32bit; }
    std::string device_name() const    { return m_device_name; }

    // Non-copyable
    MetalDevice(const MetalDevice&) = delete;
    MetalDevice& operator=(const MetalDevice&) = delete;

private:
    MetalDevice();
    ~MetalDevice();

    /// copy_texture_buffer_region / copy_texture_3d_buffer_region for a
    /// decoded 4:2:2 texture (format_422.hpp): the guest blocks decode into
    /// (or encode from) a scratch buffer of storage texels that the blit
    /// moves. @p width is already cut at the level's edge.
    [[nodiscard]] bool copy_422_buffer_region(
        void* texture, PixelFormat format, unsigned level, unsigned slice,
        unsigned x, unsigned y, unsigned z, unsigned width, unsigned height,
        unsigned depth, BackendBuffer* buffer, u64 offset, u64 row_pitch,
        u64 slice_pitch, bool to_texture);

    /// The same for an emulated format (format_emulated.hpp): guest texels
    /// transcode into (or out of) a scratch buffer of storage texels.
    [[nodiscard]] bool copy_emulated_buffer_region(
        void* texture, PixelFormat format, unsigned level, unsigned slice,
        unsigned x, unsigned y, unsigned z, unsigned width, unsigned height,
        unsigned depth, BackendBuffer* buffer, u64 offset, u64 row_pitch,
        u64 slice_pitch, bool to_texture);

    [[nodiscard]] bool ensure_stretch_blit(PixelFormat format,
                                           unsigned sample_count = 1);
    void ensure_present_gamma_resources();

    void* m_device = nullptr;          // id<MTLDevice>
    void* m_command_queue = nullptr;   // id<MTLCommandQueue>
    std::unique_ptr<BackendBuffer> m_stretch_vb;
    std::unordered_map<u32, std::unique_ptr<BackendPipeline>>
        m_stretch_pipelines;
    // metal_video_convert.mm: pipelines per colour format, the quad, and
    // scratch planes for sources without shader-read / destinations without
    // render-target use; m_video_mu guards them.
    [[nodiscard]] bool ensure_video_convert(PixelFormat color_format);
    [[nodiscard]] BackendTexture2D* video_scratch(const BackendTexture2DDesc& like, u32 width, u32 height,
                                                  bool target);
    std::mutex m_video_mu;
    std::unique_ptr<BackendBuffer> m_video_vb;
    std::unordered_map<u32, std::unique_ptr<BackendPipeline>> m_video_pipelines;
    std::unordered_map<u64, std::unique_ptr<BackendTexture2D>> m_video_scratch;

    // Cached capabilities
    usize m_typed_buffer_alignment = 256;
    u32  m_max_texture_size = 0;
    u64  m_max_buffer_size = 0;
    u64  m_recommended_working_set_size = 0;
    u32  m_max_threads = 0;
    bool m_mesh_shaders = false;
    bool m_arg_buf_tier2 = false;
    bool m_msaa_32bit = false;
    std::string m_device_name;

    void* m_gamma_lut = nullptr;
    void* m_gamma_compute_pso = nullptr;
    std::mutex m_fill_mutex;
    void* m_fill_pso_2d = nullptr;
    void* m_fill_pso_3d = nullptr;
    void* m_fill_typed_pso[2][3] = {};
    bool m_fill_tried = false;
    std::atomic<bool> m_gamma_active{false};
};

/// Tests only: drops the finished functions and pipeline states kept in this
/// process, as a new process starts without them.
void forget_compiled_pipelines_for_test();

} // namespace vitreo::graphics
