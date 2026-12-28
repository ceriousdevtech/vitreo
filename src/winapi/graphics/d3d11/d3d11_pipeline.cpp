// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d11_pipeline.cpp
/// @brief D3D11 draw execution (execute_draw) and the D3D11-to-backend state
///        translators it uses.

#include "winapi/graphics/d3d11/d3d11.hpp"
#include "winapi/graphics/d3d11/d3d11_switches.hpp"
#include "winapi/graphics/d3d11/d3d11_internal.hpp"
#include "winapi/graphics/common/graphics_locks.hpp"
#include "winapi/graphics/d3d11/d3d11_read_only_resources.hpp"
#include "winapi/graphics/d3d11/d3d11_pipeline_internal.hpp"
#include "winapi/graphics/d3d11/d3d11_state_census.hpp"
#include "winapi/graphics/d3d11/d3d11_stdcall.hpp"
#include "winapi/graphics/d3d11/d3d11_vertex_formats.hpp"
#include "winapi/graphics/dxgi/dxgi.hpp"

#include "graphics/contracts/backend_device.hpp"
#include "graphics/contracts/delta_record.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "winapi/graphics/d3d11/d3d11_draw_memo.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "winapi/graphics/common/live_diag.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/gs_passthrough.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"

#include <vitreo/diagnostics.hpp>

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <limits>
#include <map>
#include <tuple>
#include <mutex>
#include <vector>
#include <cctype>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <mach/mach_time.h>

namespace vitreo::winapi::inline d3d11 {

namespace {

// Learn D3D11_RTV_DIMENSION: TEXTURE3D. d3d11_internal.hpp cannot be included
// here -- its unqualified IID constants collide with this file's.
constexpr u32 kD3D11RtvDimensionTexture3D = 8;

// Create the file named by VITREO_D3D11_GPU_INDEX_DIAG_TRIGGER when the
// scene is ready. The next conservative index warning candidate gets one
// readback, independent of whether the ordinary warning already printed.
bool gpu_index_diagnostic_requested() {
    const char* const trigger =
        switches::d3d11::d3d11_gpu_index_diag_trigger.c_str();
    if (trigger == nullptr || trigger[0] == '\0') return false;
    static std::atomic<bool> taken{false};
    return !taken.load(std::memory_order_relaxed) && ::access(trigger, F_OK) == 0 &&
           !taken.exchange(true, std::memory_order_relaxed);
}

// Bounded bring-up diagnostic for draw rejection. Unlike the full D3D11 trace,
// this records only failures and therefore remains usable across a scene
// transition with tens of thousands of successful draws.
void pipeline_reject_diag(const char* format, ...) {
    const bool enabled = switches::d3d11::d3d11_reject_diag.enabled();
    if (!enabled) return;
    static unsigned emitted = 0;
    flockfile(stderr);
    if (emitted++ >= 96) {
        funlockfile(stderr);
        return;
    }
    std::fprintf(stderr, "[d3d11-reject pid=%d] ", static_cast<int>(::getpid()));
    va_list args;
    va_start(args, format);
    std::vfprintf(stderr, format, args);
    va_end(args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    funlockfile(stderr);
}

} // namespace

namespace {

/// The bits each component of a UINT render-target format holds (0 for a
/// component the format lacks), for the logic-op variant; false for any
/// other format (D3D11.3 17.7: logic ops are defined on UINT formats only).
bool uint_component_masks(::vitreo::graphics::PixelFormat format,
                          std::array<u32, 4>& masks) {
    using ::vitreo::graphics::PixelFormat;
    const auto set = [&masks](u32 r, u32 g, u32 b, u32 a) {
        masks = {r, g, b, a};
        return true;
    };
    switch (format) {
    case PixelFormat::R8Uint: return set(0xFFu, 0, 0, 0);
    case PixelFormat::RG8Uint: return set(0xFFu, 0xFFu, 0, 0);
    case PixelFormat::RGBA8Uint: return set(0xFFu, 0xFFu, 0xFFu, 0xFFu);
    case PixelFormat::R16Uint: return set(0xFFFFu, 0, 0, 0);
    case PixelFormat::RG16Uint: return set(0xFFFFu, 0xFFFFu, 0, 0);
    case PixelFormat::RGBA16Uint:
        return set(0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu);
    case PixelFormat::R32Uint: return set(~0u, 0, 0, 0);
    case PixelFormat::RG32Uint: return set(~0u, ~0u, 0, 0);
    case PixelFormat::RGBA32Uint: return set(~0u, ~0u, ~0u, ~0u);
    case PixelFormat::RGB10A2Uint: return set(0x3FFu, 0x3FFu, 0x3FFu, 0x3u);
    default: masks = {}; return false;
    }
}

} // namespace

namespace {

[[nodiscard]] ::vitreo::graphics::BackendBlendFactor blend_factor_from_d3d11(u32 v) {
    switch (v) {
    case 16: return ::vitreo::graphics::BackendBlendFactor::Source1Color;
    case 17: return ::vitreo::graphics::BackendBlendFactor::OneMinusSource1Color;
    case 18: return ::vitreo::graphics::BackendBlendFactor::Source1Alpha;
    case 19: return ::vitreo::graphics::BackendBlendFactor::OneMinusSource1Alpha;
    case 1:
        return ::vitreo::graphics::BackendBlendFactor::Zero;
    case 2:
        return ::vitreo::graphics::BackendBlendFactor::One;
    case 3:
        return ::vitreo::graphics::BackendBlendFactor::SourceColor;
    case 4:
        return ::vitreo::graphics::BackendBlendFactor::OneMinusSourceColor;
    case 5:
        return ::vitreo::graphics::BackendBlendFactor::SourceAlpha;
    case 6:
        return ::vitreo::graphics::BackendBlendFactor::OneMinusSourceAlpha;
    case 7:
        return ::vitreo::graphics::BackendBlendFactor::DestinationAlpha;
    case 8:
        return ::vitreo::graphics::BackendBlendFactor::OneMinusDestinationAlpha;
    case 9:
        return ::vitreo::graphics::BackendBlendFactor::DestinationColor;
    case 10:
        return ::vitreo::graphics::BackendBlendFactor::OneMinusDestinationColor;
    case 11:
        return ::vitreo::graphics::BackendBlendFactor::SourceAlphaSaturated;
    case 14:
        return ::vitreo::graphics::BackendBlendFactor::BlendColor;
    case 15:
        return ::vitreo::graphics::BackendBlendFactor::OneMinusBlendColor;
    default:
        return ::vitreo::graphics::BackendBlendFactor::One;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendBlendOperation blend_operation_from_d3d11(
    u32 value) {
    switch (value) {
    case 2: return ::vitreo::graphics::BackendBlendOperation::Subtract;
    case 3: return ::vitreo::graphics::BackendBlendOperation::ReverseSubtract;
    case 4: return ::vitreo::graphics::BackendBlendOperation::Min;
    case 5: return ::vitreo::graphics::BackendBlendOperation::Max;
    default: return ::vitreo::graphics::BackendBlendOperation::Add;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendPrimitiveTopology topology_from_d3d11(u32 t) {
    switch (t) {
    case 1:
        return ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    case 2:
        return ::vitreo::graphics::BackendPrimitiveTopology::LineList;
    case 3:
        return ::vitreo::graphics::BackendPrimitiveTopology::LineStrip;
    case 5:
        return ::vitreo::graphics::BackendPrimitiveTopology::TriangleStrip;
    default:
        return ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
    }
}

/// The primitive class a topology rasterizes as with no geometry shader:
/// adjacency topologies draw only their own lines / triangles (D3D11.3 8.15).
[[nodiscard]] ::vitreo::graphics::BackendPrimitiveTopology rasterized_topology(u32 t) {
    switch (t) {
    case 10:
    case 11:
        return ::vitreo::graphics::BackendPrimitiveTopology::LineList;
    case 12:
    case 13:
        return ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
    default:
        return topology_from_d3d11(t);
    }
}

[[nodiscard]] bool semantic_names_equal(const std::string& a,
                                        const std::string& b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

[[nodiscard]] ::vitreo::graphics::BackendCompare compare_from_d3d11(u32 v) {
    switch (v) {
    case 1:
        return ::vitreo::graphics::BackendCompare::Never;
    case 2:
        return ::vitreo::graphics::BackendCompare::Less;
    case 3:
        return ::vitreo::graphics::BackendCompare::Equal;
    case 4:
        return ::vitreo::graphics::BackendCompare::LessEqual;
    case 5:
        return ::vitreo::graphics::BackendCompare::Greater;
    case 6:
        return ::vitreo::graphics::BackendCompare::NotEqual;
    case 7:
        return ::vitreo::graphics::BackendCompare::GreaterEqual;
    case 8:
        return ::vitreo::graphics::BackendCompare::Always;
    default:
        return ::vitreo::graphics::BackendCompare::LessEqual;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendStencilOperation stencil_op_from_d3d11(u32 v) {
    using Op = ::vitreo::graphics::BackendStencilOperation;
    switch (v) {
    case 1: return Op::Keep;
    case 2: return Op::Zero;
    case 3: return Op::Replace;
    case 4: return Op::IncrementClamp;
    case 5: return Op::DecrementClamp;
    case 6: return Op::Invert;
    case 7: return Op::IncrementWrap;
    case 8: return Op::DecrementWrap;
    default: return Op::Keep;
    }
}

} // namespace

::vitreo::graphics::BackendBlendFactor d3d11_backend_blend_factor(u32 value) {
    return blend_factor_from_d3d11(value);
}

/// What execute_draw resolves for one draw up to its pipeline, in the order
/// its phases (the draw_* members below) fill it in: the call and the kind
/// of draw, the output-merger attachments, what they ask of the shaders, the
/// input assembly, the blend state and the pipeline.
struct D3D11Manager::DrawExec {
    // The call, its context and the kind of draw (set by execute_draw).
    GuestAddr context;
    bool indexed;
    u32 count;
    u32 start_location;
    i32 base_vertex;
    u32 instance_count;
    u32 first_instance;
    GuestAddr indirect_args;
    u32 indirect_offset;
    DrawVariant* variant;
    bool guest_draw;
    ImmediateScratch& scratch;
    bool translating;
    ContextState& state;
    const ::vitreo::graphics::BackendBuffer* indirect_buffer;
    bool indirect;
    StatisticsDraw& statistics;
    bool is_capture;
    bool is_mesh_geometry;
    bool capture_offscreen;
    bool is_geometry_output;
    bool is_tessellated;
    bool line_quad_pass;
    VertexShader* vs;
    PixelShader* ps;
    bool pixel_shader_disabled;

    // draw_resolve_attachments.
    std::array<::vitreo::graphics::BackendTexture2D*,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_targets{};
    std::array<::vitreo::graphics::PixelFormat,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_formats{};
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_mip_slices{};
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_array_slices{};
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_array_sizes{
        1, 1, 1, 1, 1, 1, 1, 1};
    std::array<::vitreo::graphics::BackendTexture3D*,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_targets_3d{};
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_depth_planes{};
    // The RTV's DXGI format per slot, for rules the host format cannot
    // express (render_target_has_no_alpha).
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> color_view_formats{};
    // Buffer views bound as targets: their proxies are filled from the
    // buffers before the pass and copied back after it.
    std::array<GuestAddr, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS>
        buffer_target_views{};
    ::vitreo::graphics::BackendTexture2D* depth = nullptr;
    u32 depth_mip_slice = 0;
    u32 depth_array_slice = 0;
    u32 depth_array_size = 1;
    u32 depth_view_flags = 0;

    // draw_output_merger_plan.
    bool color0_bound{};
    ::vitreo::graphics::PixelFormat color_format{};
    const ::vitreo::graphics::BackendTexture2D* primary_target{};
    bool attachmentless{};
    u32 forced_sample_count{};
    bool dual_source{};
    u32 ps_twins{};
    u32 vs_twins{};
    u32 ps_rgb32{};
    u32 vs_rgb32{};
    u32 ps_ms1{};
    u32 vs_ms1{};
    u32 ps_line_divisor{};
    bool ps_line_coverage{};
    u32 ps_minmax{};
    u32 vs_minmax{};
    u64 ps_srv_key{};
    unsigned sample_count{};
    bool ps_sample_mask{};
    LogicOpVariant logic{};

    // draw_fragment_source.
    std::shared_ptr<::vitreo::graphics::BackendBuffer> pixel_statistics{};
    std::string empty_fragment_source{};
    const std::string* fragment_source{};

    // draw_target_extents.
    ::vitreo::graphics::BackendPrimitiveClass input_class{};
    unsigned target_width{};
    unsigned target_height{};

    // draw_input_assembly.
    const ResolvedVbs* vb_memo{};
    std::vector<::vitreo::graphics::BackendVertexAttribute> attributes_built{};
    // The attributes a draw uses -- the ia-memo's own list on a hit (no
    // per-draw copy), else attributes_built.
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* attributes_in_use{};
    std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> strides{};
    std::array<bool, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> per_instance{};
    std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> step_rates{};
    std::array<bool, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> constant_slots{};
    const InputLayout* input_layout{};
    std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> stream_slot{};
    unsigned stride{};

    // draw_blend_state.
    bool blend_enabled = false;
    ::vitreo::graphics::BackendBlendFactor src_blend = ::vitreo::graphics::BackendBlendFactor::One;
    ::vitreo::graphics::BackendBlendFactor dst_blend =
        ::vitreo::graphics::BackendBlendFactor::Zero;
    std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> write_masks{
        0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF};
    std::array<bool, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> blend_enables{};
    std::array<::vitreo::graphics::BackendBlendFactor,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> source_blends{};
    std::array<::vitreo::graphics::BackendBlendFactor,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> destination_blends{};
    std::array<::vitreo::graphics::BackendBlendOperation,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> blend_operations{};
    std::array<::vitreo::graphics::BackendBlendFactor,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> source_blends_alpha{};
    std::array<::vitreo::graphics::BackendBlendFactor,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> destination_blends_alpha{};
    std::array<::vitreo::graphics::BackendBlendOperation,
               ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> blend_operations_alpha{};
    bool independent_blend = false;
    bool alpha_to_coverage = false;
    // write_masks[0], until the blend state says otherwise.
    unsigned write_mask = 0xF;

    // draw_find_pipeline.
    u64 pipeline_key{};
    // The vertex shader also captures its outputs (PIPELINE_STATISTICS).
    bool statistics_capture{};
    ::vitreo::graphics::PixelFormat depth_format{};
    bool pulling_layout{};
    bool specialize_vertex_inputs{};
    ::vitreo::graphics::BackendPipeline* pipeline{};
};

/// The backend call execute_draw fills in once the draw has its pipeline,
/// and what must live until the draw is recorded.
struct D3D11Manager::DrawEmit {
    // The translated shaders' push-constant block: s# LOD biases, the border
    // colours of s0..s7 for the border twins, then the bounds guard's view
    // sizes -- the layout dxbc_to_spirv declares (kGuardPushBlockBytes).
    struct PushConstants {
        std::array<float, kD3D11SamplerSlotCount> lod_bias{};
        std::array<std::array<float, 4>, 8> border{};
        /// Member 2: bound raw/structured buffer view sizes in words, one per
        /// t# slot then one per u# slot (0 = not a buffer view, no bounds
        /// check). Learn (ByteAddressBuffer / StructuredBuffer): reads past
        /// the view return 0 and writes are dropped; the translator enforces
        /// it from these, so each slot carries its own view's size.
        std::array<u32, ::vitreo::graphics::kGuardSizeSrvSlots +
                            ::vitreo::graphics::kGuardSizeUavSlots>
            buffer_size_words{};
        /// Member 3: SV_InstanceID bias of a vertex-capture variant.
        u32 instance_id_bias{0};
        /// Member 4: s# with a POINT mip filter (explicit-LOD rounding).
        u32 point_mip_mask{0};
        /// Member 5: the render targets' sample count (`rasterizer`).
        u32 rasterizer_sample_count{0};
        /// Member 6: s# whose bias carries the point-mip tie nudge.
        u32 point_mip_nudge_mask{0};
        /// Members 6-9 (graphics::kFixedFunctionOffset): the vertex stages'
        /// clip-space depth offset, then the pixel shader's SampleMask and
        /// viewport depth range.
        float depth_offset{0.0f};
        u32 sample_mask{0xFFFFFFFFu};
        float depth_min{0.0f};
        float depth_max{1.0f};
        /// Member 10 (graphics::kBorderHighOffset): the border colours of
        /// s8..s15 for the border twins.
        std::array<std::array<float, 4>, 8> border_high{};
        /// Member 12 (graphics::kConstantBufferLimitOffset): the elements
        /// each b# may read (fill_constant_buffer_limits).
        std::array<u32, ::vitreo::graphics::kConstantBufferLimitSlots> cb_limits{};
        /// Member 13 (graphics::kMinMaxSamplerOffset): the MINIMUM_ /
        /// MAXIMUM_ samplers' state (fill_minmax_samplers).
        std::array<std::array<u32, 4>, ::vitreo::graphics::kMinMaxSamplerSlots>
            minmax_samplers{};
        /// Member 14 (graphics::kLayerStateOffset): kLayerLimitKnown | the
        /// bound views' slice count, for a shader-written
        /// SV_RenderTargetArrayIndex (D3D11.3 17.18); then 0 (no view
        /// instancing in D3D11) and padding.
        std::array<u32, 4> layer_state{};
    };
    static_assert(offsetof(PushConstants, buffer_size_words) ==
                  ::vitreo::graphics::kGuardSizeTableOffset);
    static_assert(offsetof(PushConstants, instance_id_bias) ==
                  ::vitreo::graphics::kInstanceIdBiasOffset);
    static_assert(offsetof(PushConstants, point_mip_mask) ==
                  ::vitreo::graphics::kPointMipMaskOffset);
    static_assert(offsetof(PushConstants, rasterizer_sample_count) ==
                  ::vitreo::graphics::kRasterizerSampleCountOffset);
    static_assert(offsetof(PushConstants, point_mip_nudge_mask) ==
                  ::vitreo::graphics::kPointMipNudgeMaskOffset);
    static_assert(offsetof(PushConstants, depth_offset) ==
                  ::vitreo::graphics::kFixedFunctionOffset);
    static_assert(offsetof(PushConstants, border_high) ==
                  ::vitreo::graphics::kBorderHighOffset);
    static_assert(offsetof(PushConstants, cb_limits) ==
                  ::vitreo::graphics::kConstantBufferLimitOffset);
    static_assert(offsetof(PushConstants, minmax_samplers) ==
                  ::vitreo::graphics::kMinMaxSamplerOffset);
    static_assert(offsetof(PushConstants, layer_state) ==
                  ::vitreo::graphics::kLayerStateOffset);
    static_assert(sizeof(PushConstants) == ::vitreo::graphics::kPushBlockBytes);

    DrawExec& d;
    ::vitreo::graphics::BackendDrawCall call{};
    // ---- native-state: name prebuilt sampler / depth-stencil states.
    bool native_states{};
    // The states the call names (call.native_states, set by
    // settle_native_states); lives until the draw is recorded.
    ::vitreo::graphics::BackendNativeStates native{};
    // ---- end of native-state
    PushConstants fragment_push{};
    PushConstants vertex_push{};
    std::vector<u32> mesh_push{};  // The mesh stage's push block
    ::vitreo::graphics::BackendMeshDraw mesh_draw{};  // Call.mesh, until the draw
    bool centre_forced_sample{};
    bool per_pixel_lines{};

    // draw_assemble_indices.
    u32 ia_topology{};
    Buffer* ia_index_buffer{};
    bool ia_wide{};
    u32 ia_cut{};
    u32 ia_first_index{};
    Buffer::IndexScan translated_scan{};
    const Buffer::IndexScan* ia_scanned{};
    std::vector<u32> ia_rewritten{};
    bool ia_rewrite{};
    std::unique_ptr<::vitreo::graphics::BackendBuffer> ia_index_stream{};
    // The zero-padded streams and the vertex-pull table (draw_pad_vertex_streams,
    // draw_stage_buffers).
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>> ia_padded_streams{};

    // draw_stage_buffers, draw_stage_resources.
    d3d11::ShaderBindingLayout vs_layout{};
    d3d11::ShaderBindingLayout ps_layout{};
    bool sampler_memo{};
    // ---- native-state: the bound depth-stencil object, for
    // settle_native_states (null: the NULL default state).
    const DepthStencilState* draw_dss{};
};

/// VITREO_D3D11_SKIP_STATS: the zero-count draws execute_draw skipped, by
/// shader pair, reported every five seconds (DIAGNOSTIC).
void D3D11Manager::draw_note_zero_count(const ContextState& st, bool indexed,
                                        u32 count, u32 instance_count) {
    struct Key {
        GuestAddr vs, ps;
        u32 flags;
        bool operator<(const Key& o) const {
            return std::tie(vs, ps, flags) < std::tie(o.vs, o.ps, o.flags);
        }
    };
    static std::mutex zmu;
    static auto* hist = new std::map<Key, u64>();
    static auto last = std::chrono::steady_clock::now();
    const u32 flags = (indexed ? 1u : 0u) | (count == 0 ? 2u : 0u) |
                      (instance_count == 0 ? 4u : 0u);
    std::lock_guard<std::mutex> lk(zmu);
    ++(*hist)[Key{st.vertex_shader, st.pixel_shader, flags}];
    const auto now = std::chrono::steady_clock::now();
    if (now - last >= std::chrono::seconds(5)) {
        last = now;
        std::vector<std::pair<Key, u64>> rows(hist->begin(), hist->end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
        });
        for (usize i = 0; i < rows.size() && i < 12; ++i) {
            std::fprintf(stderr,
                         "[d3d11-zero] n=%llu indexed=%u zero_count=%u "
                         "zero_inst=%u vs=0x%llx ps=0x%llx\n",
                         static_cast<unsigned long long>(rows[i].second),
                         rows[i].first.flags & 1u,
                         (rows[i].first.flags >> 1) & 1u,
                         (rows[i].first.flags >> 2) & 1u,
                         static_cast<unsigned long long>(rows[i].first.vs),
                         static_cast<unsigned long long>(rows[i].first.ps));
        }
        hist->clear();
    }
}

/// A guest draw with a geometry, hull or domain shader bound: false (and
/// reported once) for the bindings their lowered kernels cannot serve.
bool D3D11Manager::draw_emulated_stages_servable(ContextState& state) {
    // The geometry, hull and domain stages run through their own
    // translations (lowered kernels), which have no R32G32B32
    // typed-buffer variant (rgb32_buffer_srv_mask).
    bool beyond = false;
    const u32 emulated_rgb32 =
        (state.geometry_shader != 0
             ? rgb32_buffer_srv_mask(state.geometry_shader_resources,
                                     beyond)
             : 0u) |
        (state.hull_shader != 0
             ? rgb32_buffer_srv_mask(state.hull_shader_resources, beyond)
             : 0u) |
        (state.domain_shader != 0
             ? rgb32_buffer_srv_mask(state.domain_shader_resources,
                                     beyond)
             : 0u);
    // Their kernels are translated without border twins either: a
    // sampler whose border colour Metal cannot express samples there
    // with a transparent-black border.
    if ((state.geometry_shader != 0 &&
         border_twin_mask(state.geometry_samplers) != 0) ||
        (state.hull_shader != 0 &&
         border_twin_mask(state.hull_samplers) != 0) ||
        (state.domain_shader != 0 &&
         border_twin_mask(state.domain_samplers) != 0)) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: a sampler "
                         "with a BORDER colour other than transparent "
                         "black or opaque white (comparing: a red other "
                         "than 0 or 1) bound to a geometry, hull or "
                         "domain shader samples a transparent-black "
                         "border\n");
        }
    }
    if (emulated_rgb32 != 0 || beyond) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: an R32G32B32 "
                         "typed buffer view bound to a geometry, hull or "
                         "domain shader\n");
        }
        return false;
    }
    // Nor a 2D-declared variant of a multisample view of a one-sample
    // texture (single_sample_ms_srv_mask): Metal cannot bind that view
    // to their texture2d_ms.
    bool ms1_beyond = false;
    const u32 emulated_ms1 =
        (state.geometry_shader != 0
             ? single_sample_ms_srv_mask(state.geometry_shader_resources,
                                         ms1_beyond)
             : 0u) |
        (state.hull_shader != 0
             ? single_sample_ms_srv_mask(state.hull_shader_resources,
                                         ms1_beyond)
             : 0u) |
        (state.domain_shader != 0
             ? single_sample_ms_srv_mask(state.domain_shader_resources,
                                         ms1_beyond)
             : 0u);
    if (emulated_ms1 != 0 || ms1_beyond) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: a "
                         "TEXTURE2DMS view of a one-sample texture bound "
                         "to a geometry, hull or domain shader\n");
        }
        return false;
    }
    return true;
}

/// The attachments the bound RTVs and DSV resolve to (om-memo).
void D3D11Manager::draw_resolve_attachments(DrawExec& d) {
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool capture_offscreen = d.capture_offscreen;
    auto& color_targets = d.color_targets;
    auto& color_formats = d.color_formats;
    auto& color_mip_slices = d.color_mip_slices;
    auto& color_array_slices = d.color_array_slices;
    auto& color_array_sizes = d.color_array_sizes;
    auto& color_targets_3d = d.color_targets_3d;
    auto& color_depth_planes = d.color_depth_planes;
    auto& color_view_formats = d.color_view_formats;
    auto& buffer_target_views = d.buffer_target_views;
    ::vitreo::graphics::BackendTexture2D*& depth = d.depth;
    u32& depth_mip_slice = d.depth_mip_slice;
    u32& depth_array_slice = d.depth_array_slice;
    u32& depth_array_size = d.depth_array_size;
    u32& depth_view_flags = d.depth_view_flags;
    if (capture_offscreen) {  // An in-pass capture keeps the guest's
        // Rasterization is off, so nothing reaches this target; it exists
        // because a pass needs one, and a streaming draw commonly binds no
        // render target at all.
        color_targets[0] = variant->target;
        color_formats[0] = ::vitreo::graphics::PixelFormat::RGBA8Unorm;
    }
    // ---- om-memo (d3d11_draw_memo.hpp): the attachments the bound
    // RTVs and DSV resolve to, keyed by their stamps and the texture-backend
    // generation (a texture's backend object replaced under a live view).
    const bool om_memo =
        !capture_offscreen && scratch.memo_on(d3d11::draw_memo::Part::OmMemo);
    const bool om_verify = om_memo && d3d11::draw_memo::verify();
    OmMemo& om = scratch.om_memo;
    const bool om_keys_match =
        om.valid && om.rt_stamp == state.render_targets.stamp() &&
        om.dsv_stamp == state.depth_stencil_view.stamp() &&
        om.backend_gen == texture_backend_gen();
    const bool om_hit = om_memo && !om_verify &&
                        (om_keys_match ||
                         (om.valid && d3d11::draw_memo::ignore_keys()));
    std::array<Texture2D*, ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS> rt_diag{};
    // A render target's diagnostics: who drew into it last, and the
    // (VS, GS, PS) set the rt-dump lists. A memo hit replays them.
    const auto note_rt_diag = [&](Texture2D& texture) {
        // A translating deferred context writes no texture record: these
        // DIAGNOSTIC fields are the immediate context's.
        if (translating) return;
        ++texture.diag_rt_draws;
        texture.diag_rt_writer = state.pixel_shader;
        texture.diag_rt_writer_vs = state.vertex_shader;
        texture.diag_rt_writer_gs = state.geometry_shader;
        if (m_diag_draw_pairs_armed) [[unlikely]] {
            note_diag_draw_pair(texture, state);
        }
    };
    if (om_hit) {
        ++scratch.r4.om_hits;
        color_targets = om.color_targets;
        color_formats = om.color_formats;
        color_mip_slices = om.color_mip_slices;
        color_array_slices = om.color_array_slices;
        color_array_sizes = om.color_array_sizes;
        color_targets_3d = om.color_targets_3d;
        color_depth_planes = om.color_depth_planes;
        color_view_formats = om.color_view_formats;
        buffer_target_views = om.buffer_target_views;
        for (Texture2D* tex : om.rt_diag) {
            if (tex != nullptr) note_rt_diag(*tex);
        }
    } else {
        if (om_memo) ++scratch.r4.om_misses;
        for (u32 slot = 0; slot < state.render_targets.size() &&
                           !capture_offscreen;
             ++slot) {
            if (state.render_targets[slot] == 0) continue;
            auto rtv = m_render_target_views.find_live(state.render_targets[slot]);
            if (rtv == nullptr) continue;
            if (rtv->buffer != 0) {
                // D3D11_RTV_DIMENSION_BUFFER: a NumElements x 1 target
                // (sync_buffer_render_target).
                if (!rtv->buffer_proxy || slot >= color_targets.size()) {
                    continue;
                }
                color_targets[slot] = rtv->buffer_proxy.get();
                color_formats[slot] = backend_format(rtv->format);
                color_view_formats[slot] = rtv->format;
                buffer_target_views[slot] = m_render_target_views.key_of(*rtv);
                continue;
            }
            auto tex = m_textures.find_live(rtv->texture);
            if (tex == nullptr) continue;
            // A Texture3D view (D3D11_TEX3D_RTV) covers the W slices
            // [FirstWSlice, FirstWSlice + WSize) of one mip. A draw renders into
            // FirstWSlice unless its vertex/geometry stage writes
            // SV_RenderTargetArrayIndex, which then selects a slice relative to
            // FirstWSlice (an index outside the view renders slice 0 of it). A
            // renderer can fill a colour-grading LUT this way: one instanced quad
            // per W slice, routed by the index.
            if (rtv->view_dimension == kD3D11RtvDimensionTexture3D) {
                if (!tex->backend_3d) continue;
                rt_diag[slot] = &(*tex);  // om-memo replays these
                note_rt_diag((*tex));
                color_targets_3d[slot] = tex->backend_3d.get();
                color_depth_planes[slot] = rtv->first_array_slice;
                color_formats[slot] = backend_format(rtv->format);
                color_view_formats[slot] = rtv->format;
                color_mip_slices[slot] = rtv->mip_slice;
                color_array_sizes[slot] = std::max(1u, rtv->array_size);
                continue;
            }
            if (tex->backend) {
                rt_diag[slot] = &(*tex);  // om-memo replays these
                note_rt_diag((*tex));
                color_formats[slot] = backend_format(rtv->format);
                // A chroma view of a planar video texture renders into its
                // half-size chroma plane (Learn DXGI_FORMAT NV12).
                color_targets[slot] =
                    tex->backend->view_plane(color_formats[slot]);
                color_view_formats[slot] = rtv->format;
                color_mip_slices[slot] = rtv->mip_slice;
                color_array_slices[slot] = rtv->first_array_slice;
                color_array_sizes[slot] = rtv->array_size;
            }
        }
    }
    // ---- end of the memo (the DSV half follows)
    Texture2D* depth_diag = nullptr;
    if (om_hit) {
        depth_diag = om.depth_diag;
        depth = om.depth;
        depth_mip_slice = om.depth_mip_slice;
        depth_array_slice = om.depth_array_slice;
        depth_array_size = om.depth_array_size;
        depth_view_flags = om.depth_view_flags;
    } else {
        if (state.depth_stencil_view != 0 && !capture_offscreen) {
            auto dsv = m_depth_stencil_views.find_live(state.depth_stencil_view);
            if (dsv != nullptr) {
                auto tex = m_textures.find_live(dsv->texture);
                if (tex != nullptr && tex->backend) {
                    depth = tex->backend.get();
                    depth_mip_slice = dsv->mip_slice;
                    depth_array_slice = dsv->first_array_slice;
                    depth_array_size = dsv->array_size;
                    depth_view_flags = dsv->flags;
                    depth_diag = &(*tex);
                }
            }
        }
    }
    if (depth_diag != nullptr && m_diag_draw_pairs_armed) [[unlikely]] {
        note_diag_draw_pair(*depth_diag, state);
    }
    // ---- om-memo: keep what this draw resolved (verify: compare first).
    if (om_memo && !om_hit) {
        if (om_verify && om_keys_match &&
            (om.color_targets != color_targets ||
             om.color_formats != color_formats ||
             om.color_mip_slices != color_mip_slices ||
             om.color_array_slices != color_array_slices ||
             om.color_array_sizes != color_array_sizes ||
             om.color_targets_3d != color_targets_3d ||
             om.color_depth_planes != color_depth_planes ||
             om.color_view_formats != color_view_formats ||
             om.buffer_target_views != buffer_target_views ||
             om.depth != depth || om.depth_mip_slice != depth_mip_slice ||
             om.depth_array_slice != depth_array_slice ||
             om.depth_array_size != depth_array_size ||
             om.depth_view_flags != depth_view_flags)) {
            std::fprintf(stderr, "[r4] VERIFY FAILED: the memoised "
                                 "attachments differ from the resolved ones\n");
            std::abort();
        }
        om.valid = true;
        om.rt_stamp = state.render_targets.stamp();
        om.dsv_stamp = state.depth_stencil_view.stamp();
        om.backend_gen = texture_backend_gen();
        om.color_targets = color_targets;
        om.color_formats = color_formats;
        om.color_mip_slices = color_mip_slices;
        om.color_array_slices = color_array_slices;
        om.color_array_sizes = color_array_sizes;
        om.color_targets_3d = color_targets_3d;
        om.color_depth_planes = color_depth_planes;
        om.color_view_formats = color_view_formats;
        om.buffer_target_views = buffer_target_views;
        om.rt_diag = rt_diag;
        om.depth_diag = depth_diag;
        om.depth = depth;
        om.depth_mip_slice = depth_mip_slice;
        om.depth_array_slice = depth_array_slice;
        om.depth_array_size = depth_array_size;
        om.depth_view_flags = depth_view_flags;
    }
    if (om_memo &&
        d3d11::draw_memo::count_tick(scratch.r4.om_hits + scratch.r4.om_misses)) {
        std::fprintf(stderr, "[r4] om-memo hits=%llu misses=%llu\n",
                     static_cast<unsigned long long>(scratch.r4.om_hits),
                     static_cast<unsigned long long>(scratch.r4.om_misses));
    }
    // ---- end of the memo
}

/// What the attachments and bound state ask of the shaders: UAV-only
/// rendering, dual-source blending, the border-twin / RGB32 / one-sample
/// multisample / min-max variants, the sample count and mask, and the
/// logic-op variant. False when the draw is skipped.
bool D3D11Manager::draw_output_merger_plan(DrawExec& d) {
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool capture_offscreen = d.capture_offscreen;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    const bool line_quad_pass = d.line_quad_pass;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    auto& color_targets = d.color_targets;
    auto& color_formats = d.color_formats;
    auto& color_targets_3d = d.color_targets_3d;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    LogicOpVariant& logic = d.logic;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    const auto color_slot_samples = [&](u32 slot) -> unsigned {
        if (color_targets_3d[slot] != nullptr) return 1u;
        return std::max(1u, color_targets[slot]->desc().sample_count);
    };
    const auto color_slot_bound = [&](u32 slot) {
        return color_targets[slot] != nullptr ||
               color_targets_3d[slot] != nullptr;
    };
    ::vitreo::graphics::BackendTexture2D* color0 = color_targets[0];
    const bool color0_bound = color_slot_bound(0);
    const ::vitreo::graphics::PixelFormat color_format = color_formats[0];
    const ::vitreo::graphics::BackendTexture2D* primary_target =
        color0 != nullptr ? color0 : depth;
    bool any_color_bound = false;
    for (u32 slot = 0; slot < color_targets.size(); ++slot) {
        any_color_bound |= color_slot_bound(slot);
    }
    // Learn (OMSetRenderTargetsAndUnorderedAccessViews; D3D11.1 "UAV-only
    // rendering", D3D11_RASTERIZER_DESC1::ForcedSampleCount): a draw with no
    // RTV and no DSV still rasterizes. The viewport bounds it, the pixel
    // shader's UAV writes are its output, and it runs at ForcedSampleCount
    // samples (one when that is zero). Dropping such a draw would leave the
    // resources that its UAV writes fill unwritten.
    const bool attachmentless =
        primary_target == nullptr && !any_color_bound && !capture_offscreen;
    if (primary_target == nullptr && !color0_bound && !attachmentless) {
        pipeline_diag("Draw skipped: no render or depth-stencil target");
        return false;
    }
    u32 forced_sample_count = 0;
    if (state.rasterizer_state != 0) {
        const auto rs = m_rasterizer_states.find_live(state.rasterizer_state);
        if (rs != nullptr) {
            forced_sample_count = rs->desc.forced_sample_count;
        }
    }
    unsigned attachmentless_samples =
        attachmentless && forced_sample_count != 0 ? forced_sample_count : 1u;
    if (attachmentless && attachmentless_samples > 1 &&
        !m_backend.supports_texture_sample_count(attachmentless_samples)) {
        // D3D11.3 3.5.6.4: UAV-only rasterization at ForcedSampleCount 8 (and
        // 16 at FL 11_1). Metal rasterizes at most at the sample counts the
        // device supports (rasterSampleCount; 8 is refused on Apple GPUs), so
        // this device reports UAVOnlyRenderingForcedSampleCount FALSE, which
        // makes the draw's result undefined (3.5.6.4) -- it is not drawn.
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: UAV-only "
                         "rendering at ForcedSampleCount %u (a sample count "
                         "the GPU cannot rasterize)\n",
                         attachmentless_samples);
        }
        pipeline_diag("Draw skipped: UAV-only ForcedSampleCount %u",
                      attachmentless_samples);
        return false;
    }
    bool dual_source = false;
    if (const auto blend = m_blend_states.find_live(state.blend_state);
        !is_capture && blend != nullptr &&
        blend->desc.blend_enable[0]) {
        const auto& desc = blend->desc;
        for (u32 factor : {desc.src_blend[0], desc.dest_blend[0],
                           desc.src_blend_alpha[0], desc.dest_blend_alpha[0]}) {
            dual_source |= factor >= 16 && factor <= 19;
        }
    }
    if (dual_source) {
        bool extra_targets = false;
        for (u32 slot = 1; slot < color_targets.size(); ++slot) {
            extra_targets |= color_slot_bound(slot);
        }
        if (pixel_shader_disabled || !color0_bound || extra_targets) {
            pipeline_diag("Draw rejected: dual-source blending requires PS and RT0 only");
            return false;
        }
        if (translating) {
            refuse_translation("a dual-source blend variant");
            return false;
        }
        auto& shader = (*ps);
        if (!shader.dual_source_compile_attempted) {
            shader.dual_source_compile_attempted = true;
            if (!compile_shader_to_msl(shader.bytecode.data(), shader.bytecode.size(),
                                       false, shader.dual_source_msl, true)) {
                pipeline_diag("Dual-source pixel shader translation failed");
            }
        }
        if (shader.dual_source_msl.empty()) return false;
    }
    // Border colours Metal cannot express take a shader variant that samples
    // through border twins (border_twin_mask), compiled once per mask.
    const u32 ps_twins = pixel_shader_disabled
        ? 0u : sampler_stage_summary(scratch, 0, state.pixel_samplers).border_twins;
    const u32 vs_twins = is_geometry_output
        ? 0u : sampler_stage_summary(scratch, 1, state.vertex_samplers).border_twins;
    // R32G32B32 typed buffer views, read through a variant as three R32
    // texels per element (rgb32_buffer_srv_mask). The vertex stage of a
    // geometry-output or tessellated draw is not the guest's VS.
    bool rgb32_unservable = false;
    bool ms1_unservable = false;
    u32 ps_rgb32 = 0;
    u32 vs_rgb32 = 0;
    u32 ps_ms1 = 0;
    u32 vs_ms1 = 0;
    if (!pixel_shader_disabled) {
        const SrvStageSummary& ps_srvs =
            srv_stage_summary(scratch, 0, state.pixel_shader_resources);
        ps_rgb32 = ps_srvs.rgb32;
        ps_ms1 = ps_srvs.ms1;
        rgb32_unservable = rgb32_unservable || ps_srvs.rgb32_unservable;
        ms1_unservable = ms1_unservable || ps_srvs.ms1_unservable;
    }
    if (!is_geometry_output && !is_tessellated) {
        const SrvStageSummary& vs_srvs =
            srv_stage_summary(scratch, 1, state.vertex_shader_resources);
        vs_rgb32 = vs_srvs.rgb32;
        vs_ms1 = vs_srvs.ms1;
        rgb32_unservable = rgb32_unservable || vs_srvs.rgb32_unservable;
        ms1_unservable = ms1_unservable || vs_srvs.ms1_unservable;
    }
    if (rgb32_unservable) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: an R32G32B32 "
                         "typed buffer view at t32 or above\n");
        }
        return false;
    }
    // Multisample views of one-sample textures, read through a variant
    // declaring them 2D (single_sample_ms_srv_mask).
    if (ms1_unservable) {
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: a TEXTURE2DMS "
                         "view of a one-sample texture at t32 or above\n");
        }
        return false;
    }
    // A line-quad pass's pixel shader: SV_PrimitiveID counts D3D
    // primitives, and an alpha-antialiased line scales o0.a by its coverage
    // (DxbcTranslationOptions::line_quad_primitive_divisor /
    // line_coverage_alpha).
    const u32 ps_line_divisor =
        line_quad_pass && !pixel_shader_disabled ? variant->line_quad_divisor
                                                 : 0u;
    const bool ps_line_coverage = line_quad_pass && !pixel_shader_disabled &&
                                  variant->line_coverage_alpha;
    // MINIMUM_ / MAXIMUM_ samplers: the variant reducing in the shader
    // (minmax_sampler_mask).
    const u32 ps_minmax = pixel_shader_disabled
        ? 0u : sampler_stage_summary(scratch, 0, state.pixel_samplers).minmax;
    const u32 vs_minmax = is_geometry_output || is_tessellated
        ? 0u : sampler_stage_summary(scratch, 1, state.vertex_samplers).minmax;
    const u64 ps_srv_key = static_cast<u64>(ps_ms1) |
                           (static_cast<u64>(ps_line_divisor) << 32) |
                           (ps_line_coverage ? (1ull << 40) : 0ull) |
                           (static_cast<u64>(ps_minmax) << 44);
    const unsigned sample_count = attachmentless ? attachmentless_samples
        : color0_bound
        ? color_slot_samples(0)
        : std::max(1u, primary_target->desc().sample_count);
    // D3D11.3 17.17: SampleMask "is always applied, regardless of whether
    // Multisample rendertargets are bound", its first n bits masking an
    // n-sample target's coverage (bit 0 gates a single-sample write). Metal
    // has no pipeline sample mask, so a mask that clears a sample the
    // target has takes a pixel-shader variant writing [[sample_mask]] (or a
    // mask-only fragment function when no pixel shader is bound).
    const u32 target_samples_mask = sample_count >= 32
        ? 0xFFFFFFFFu : ((1u << sample_count) - 1u);
    const bool ps_sample_mask = !is_capture &&
        (state.sample_mask & target_samples_mask) != target_samples_mask;
    // D3D11.3 17.7 output-merger logic op (CreateBlendState1; RT[0]'s desc
    // applies to every target, IndependentBlendEnable being FALSE): Metal
    // has none, so a pixel-shader variant reads each UINT target through
    // framebuffer fetch and writes op(output, target) with blending off.
    // Logic ops exist only on UINT formats; any other target takes the
    // shader's output unchanged (17.7: "undefined rendering otherwise").
    if (!is_capture && !pixel_shader_disabled && state.blend_state != 0) {
        const auto blend = m_blend_states.find_live(state.blend_state);
        if (blend != nullptr &&
            blend->desc.logic_op_enable[0] != 0) {
            logic.op = blend->desc.logic_op[0];
            for (u32 slot = 0; slot < color_formats.size(); ++slot) {
                if (color_slot_bound(slot) &&
                    uint_component_masks(color_formats[slot],
                                         logic.component_masks[slot])) {
                    logic.targets |= 1u << slot;
                }
            }
        }
    }
    d.color0_bound = color0_bound;
    d.color_format = color_format;
    d.primary_target = primary_target;
    d.attachmentless = attachmentless;
    d.forced_sample_count = forced_sample_count;
    d.dual_source = dual_source;
    d.ps_twins = ps_twins;
    d.vs_twins = vs_twins;
    d.ps_rgb32 = ps_rgb32;
    d.vs_rgb32 = vs_rgb32;
    d.ps_ms1 = ps_ms1;
    d.vs_ms1 = vs_ms1;
    d.ps_line_divisor = ps_line_divisor;
    d.ps_line_coverage = ps_line_coverage;
    d.ps_minmax = ps_minmax;
    d.vs_minmax = vs_minmax;
    d.ps_srv_key = ps_srv_key;
    d.sample_count = sample_count;
    d.ps_sample_mask = ps_sample_mask;
    return true;
}

/// The fragment source the draw's pipeline uses: the pixel shader's own
/// translation or the variant the plan asks for, compiled on first use.
/// False when the draw is skipped.
bool D3D11Manager::draw_fragment_source(DrawExec& d) {
    const GuestAddr context = d.context;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const bool dual_source = d.dual_source;
    const u32 ps_twins = d.ps_twins;
    const u32 ps_rgb32 = d.ps_rgb32;
    const u32 ps_ms1 = d.ps_ms1;
    const u32 ps_line_divisor = d.ps_line_divisor;
    const bool ps_line_coverage = d.ps_line_coverage;
    const u32 ps_minmax = d.ps_minmax;
    const u64 ps_srv_key = d.ps_srv_key;
    const unsigned sample_count = d.sample_count;
    const bool ps_sample_mask = d.ps_sample_mask;
    LogicOpVariant& logic = d.logic;
    const std::string& empty_fragment_source = d.empty_fragment_source;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    if (!pixel_shader_disabled && sample_count > 1 && depth != nullptr &&
        ps->early_depth_uav_writes) {
        // The translated shader performs a pixel's UAV side effects in the
        // invocation at its lowest covered sample (Metal runs a fragment
        // function that writes memory once per covered sample). Under
        // [earlydepthstencil] a sample the depth/stencil test rejects is
        // never invoked, and Metal cannot tell the shader which samples
        // passed ([[sample_mask]] stays the raster coverage, even with
        // post_depth_coverage; measured on Apple9) -- so where exactly the
        // lowest covered sample fails, D3D's one invocation (16.10) is lost.
        bool tested = true;  // the default state has DepthEnable TRUE
        if (state.depth_stencil_state != 0) {
            const auto dss = m_depth_stencil_states.find_live(state.depth_stencil_state);
            if (dss != nullptr) {
                tested = dss->desc.depth_enable != 0 ||
                         dss->desc.stencil_enable != 0;
            }
        }
        static bool reported = false;
        if (tested && !reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw: [earlydepthstencil] "
                         "pixel shader UAV writes on a multisampled target are "
                         "skipped where the depth/stencil test rejects the "
                         "pixel's lowest covered sample\n");
        }
    }
    // PIPELINE_STATISTICS building here: the pixel shader counts its
    // invocations (DxbcTranslationOptions::count_pixel_invocations) into
    // the interval's record. A NULL pixel shader counts nothing (D3D11.3
    // 20.4.7).
    d.pixel_statistics =
        !pixel_shader_disabled ? statistics_record_for_draw(context) : nullptr;
    const std::shared_ptr<::vitreo::graphics::BackendBuffer>& pixel_statistics =
        d.pixel_statistics;
    const bool count_pixels = pixel_statistics != nullptr;
    const std::string* twin_fragment = nullptr;
    if (translating &&
        (logic.targets != 0 || ps_twins != 0 || ps_rgb32 != 0 ||
         count_pixels || ps_srv_key != 0 ||
         (ps_sample_mask && !pixel_shader_disabled))) {
        // Built lazily into the shader record, which the immediate context
        // writes too.
        refuse_translation("a pixel-shader variant");
        return false;
    }
    if (logic.targets != 0) {
        auto& shader = (*ps);
        const u64 base_key = ps_twins | (dual_source ? 0x10000u : 0u) |
                             (ps_sample_mask ? 0x20000u : 0u) |
                             (count_pixels ? 0x40000u : 0u) |
                             (static_cast<u64>(ps_rgb32) << 32);
        std::string key = std::to_string(base_key) + ":" +
                          std::to_string(ps_srv_key) + ":" +
                          std::to_string(logic.op) + ":" +
                          std::to_string(logic.targets);
        for (const auto& masks : logic.component_masks) {
            for (const u32 bits : masks) key += ":" + std::to_string(bits);
        }
        auto found = shader.logic_variants.find(key);
        if (found == shader.logic_variants.end()) {
            std::string msl;
            if (!compile_shader_to_msl(shader.bytecode.data(),
                                       shader.bytecode.size(), false, msl,
                                       dual_source, nullptr, ps_twins,
                                       ps_sample_mask, ps_rgb32, &logic,
                                       count_pixels, ps_ms1,
                                       ps_line_coverage,
                                       ps_line_divisor, ps_minmax)) {
                pipeline_diag("Pixel shader logic-op variant translation "
                              "failed");
            }
            found = shader.logic_variants.emplace(key, std::move(msl)).first;
        }
        if (found->second.empty()) return false;
        twin_fragment = &found->second;
    } else if (ps_twins != 0 || ps_rgb32 != 0 || count_pixels ||
        ps_srv_key != 0 || (ps_sample_mask && !pixel_shader_disabled)) {
        auto& shader = (*ps);
        const std::pair<u64, u64> key{
            ps_twins | (dual_source ? 0x10000u : 0u) |
                (ps_sample_mask ? 0x20000u : 0u) |
                (count_pixels ? 0x40000u : 0u) |
                (static_cast<u64>(ps_rgb32) << 32),
            ps_srv_key};
        auto found = shader.border_variants.find(key);
        if (found == shader.border_variants.end()) {
            std::string msl;
            if (!compile_shader_to_msl(shader.bytecode.data(),
                                       shader.bytecode.size(), false, msl,
                                       dual_source, nullptr, ps_twins,
                                       ps_sample_mask, ps_rgb32, nullptr,
                                       count_pixels, ps_ms1,
                                       ps_line_coverage,
                                       ps_line_divisor, ps_minmax)) {
                pipeline_diag("Pixel shader variant translation failed");
            }
            found = shader.border_variants.emplace(key, std::move(msl)).first;
        }
        if (found->second.empty()) return false;
        twin_fragment = &found->second;
    }
    // No pixel shader: the mask still limits which samples the draw's depth
    // and stencil writes reach, so a fragment function writes only it.
    static const std::string mask_only_fragment_source =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct vitreo_mask_out { uint mask [[sample_mask]]; };\n"
        "fragment vitreo_mask_out main0(constant uint* vitreo_push "
        "[[buffer(0)]]) {\n"
        "    return { vitreo_push[" +
        std::to_string(::vitreo::graphics::kFixedFunctionOffset / 4u + 1u) +
        "u] };\n"
        "}\n";
    const std::string& fragment_source = pixel_shader_disabled
        ? (ps_sample_mask ? mask_only_fragment_source : empty_fragment_source)
        : twin_fragment != nullptr
        ? *twin_fragment
        : (dual_source ? ps->dual_source_msl : ps->msl_source);
    d.fragment_source = &fragment_source;
    return true;
}

/// The primitive class and the target extent; false when the bound
/// targets disagree in size, sample count or slice count.
bool D3D11Manager::draw_target_extents(DrawExec& d) {
    DrawVariant* const variant = d.variant;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    auto& color_targets = d.color_targets;
    auto& color_mip_slices = d.color_mip_slices;
    auto& color_array_sizes = d.color_array_sizes;
    auto& color_targets_3d = d.color_targets_3d;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const u32 depth_mip_slice = d.depth_mip_slice;
    const u32 depth_array_size = d.depth_array_size;
    const bool color0_bound = d.color0_bound;
    const ::vitreo::graphics::BackendTexture2D* const primary_target = d.primary_target;
    const bool attachmentless = d.attachmentless;
    const unsigned sample_count = d.sample_count;
    // Attachment geometry, whichever resource kind backs the slot. A volume
    // attachment is never multisampled.
    const auto color_slot_width = [&](u32 slot) -> unsigned {
        if (color_targets_3d[slot] != nullptr) {
            return std::max(1u, color_targets_3d[slot]->desc().width >>
                                    color_mip_slices[slot]);
        }
        return std::max(1u, color_targets[slot]->desc().width >>
                                color_mip_slices[slot]);
    };
    const auto color_slot_height = [&](u32 slot) -> unsigned {
        if (color_targets_3d[slot] != nullptr) {
            return std::max(1u, color_targets_3d[slot]->desc().height >>
                                    color_mip_slices[slot]);
        }
        return std::max(1u, color_targets[slot]->desc().height >>
                                color_mip_slices[slot]);
    };
    const auto color_slot_samples = [&](u32 slot) -> unsigned {
        if (color_targets_3d[slot] != nullptr) return 1u;
        return std::max(1u, color_targets[slot]->desc().sample_count);
    };
    const auto color_slot_bound = [&](u32 slot) {
        return color_targets[slot] != nullptr ||
               color_targets_3d[slot] != nullptr;
    };
    // D3D11_VIEWPORT_BOUNDS_MAX is 32767, but the rasterizer never produces a
    // pixel beyond D3D11_REQ_RENDER_TO_BUFFER_WINDOW_WIDTH (16384).
    const auto attachmentless_extent = [&](float origin, float size) {
        const float end = std::ceil(origin + size);
        return static_cast<unsigned>(
            std::clamp(end, 1.0f, 16384.0f));
    };
    // Metal needs the drawn primitive class on a pipeline whose vertex stage
    // writes the render-target array index; always supplying it keeps the
    // rule local. A capture pass rasterizes nothing and leaves it open.
    const ::vitreo::graphics::BackendPrimitiveClass input_class = is_capture
        ? ::vitreo::graphics::BackendPrimitiveClass::Unspecified
        : is_tessellated ? ::vitreo::graphics::BackendPrimitiveClass::Triangle
        : ::vitreo::graphics::primitive_class_of(is_geometry_output
            ? variant->topology
            : rasterized_topology(state.primitive_topology));
    const unsigned target_width = attachmentless
        ? attachmentless_extent(state.viewports[0][0], state.viewports[0][2])
        : color0_bound
        ? color_slot_width(0)
        : std::max(1u, primary_target->desc().width >> depth_mip_slice);
    const unsigned target_height = attachmentless
        ? attachmentless_extent(state.viewports[0][1], state.viewports[0][3])
        : color0_bound
        ? color_slot_height(0)
        : std::max(1u, primary_target->desc().height >> depth_mip_slice);
    for (u32 slot = 1; slot < color_targets.size(); ++slot) {
        if (!color_slot_bound(slot)) continue;
        if (color_slot_samples(slot) != sample_count ||
            color_slot_width(slot) != target_width ||
            color_slot_height(slot) != target_height ||
            color_array_sizes[slot] != color_array_sizes[0]) {
            pipeline_diag(
                "Draw skipped: MRT slot %u dimensions/sample mismatch", slot);
            return false;
        }
    }
    if (depth != nullptr) {
        const unsigned depth_width =
            std::max(1u, depth->desc().width >> depth_mip_slice);
        const unsigned depth_height =
            std::max(1u, depth->desc().height >> depth_mip_slice);
        const unsigned target_array_size =
            color0_bound ? color_array_sizes[0] : depth_array_size;
        if (std::max(1u, depth->desc().sample_count) != sample_count ||
            depth_width != target_width || depth_height != target_height ||
            depth_array_size != target_array_size) {
            pipeline_diag(
                "Draw skipped: depth dimensions/sample mismatch");
            return false;
        }
    }
    d.input_class = input_class;
    d.target_width = target_width;
    d.target_height = target_height;
    return true;
}

/// The vertex attributes, strides and stream mapping the input layout and
/// the vertex shader's signature give (ia-memo, vb-memo). False
/// when the draw is skipped.
bool D3D11Manager::draw_input_assembly(DrawExec& d) {
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    VertexShader* const vs = d.vs;
    auto& attributes_built = d.attributes_built;
    auto& strides = d.strides;
    auto& per_instance = d.per_instance;
    auto& step_rates = d.step_rates;
    auto& constant_slots = d.constant_slots;
    auto& stream_slot = d.stream_slot;
    // ---- vb-memo: the backend buffer behind each IA slot.
    const ResolvedVbs* vb_memo =
        scratch.memo_on(d3d11::draw_memo::Part::VbMemo)
            ? &resolved_vertex_buffers(scratch, state.vertex_buffers)
            : nullptr;
    // ---- end of the vb-memo
    const auto vertex_slot_bound = [&](u32 slot) {
        if (slot >= state.vertex_buffers.size() ||
            state.vertex_buffers[slot] == 0) {
            return false;
        }
        if (vb_memo != nullptr) return vb_memo->buffers[slot] != nullptr;
        const auto found = m_buffers.find_live(state.vertex_buffers[slot]);
        return found != nullptr && found->backend != nullptr;
    };
    // The attributes a draw uses -- the ia-memo's own list on a hit (no
    // per-draw copy), else attributes_built.
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* attributes_in_use =
        &attributes_built;
    // Backend stream -> IA slot. The input layout fixed this at creation
    // (InputLayout::stream_slot): a slot with a Metal buffer index keeps that
    // stream, and a higher slot rides on a bindable stream the layout's own
    // slots leave free. A stream the layout does not claim is its own slot,
    // which is also the whole mapping when no layout is bound.
    const auto bound_layout = m_input_layouts.find_live(state.input_layout);
    const InputLayout* input_layout = bound_layout != nullptr
        ? &(*bound_layout) : nullptr;
    for (u32 stream = 0; stream < stream_slot.size(); ++stream) {
        stream_slot[stream] =
            input_layout != nullptr &&
                    input_layout->stream_slot[stream] !=
                        InputLayout::kNoBackendStream
                ? input_layout->stream_slot[stream]
                : stream;
        strides[stream] = state.vertex_buffer_strides[stream_slot[stream]];
    }
    if (state.input_layout != 0) {
        auto layout = m_input_layouts.find_live(state.input_layout);
        if (layout != nullptr) {
            std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>
                inferred{};
            // ---- ia-memo (d3d11_draw_memo.hpp): what the layout and
            // the vertex shader's input signature make of each element,
            // kept on the layout (immutable) for the shader it last met
            // (VertexShader::serial, never reused).
            // The memo lives on the layout record, shared with the
            // immediate context: a translating deferred context neither
            // reads nor writes it.
            const bool ia_memo =
                !translating && scratch.memo_on(d3d11::draw_memo::Part::IaMemo);
            InputLayout::IaMemo& ia = layout->ia_memo;
            const bool ia_verify = ia_memo && d3d11::draw_memo::verify();
            if (ia_memo && !ia_verify && ia.valid &&
                (ia.vs_serial == vs->serial ||
                 d3d11::draw_memo::ignore_keys())) {
                ++scratch.r4.ia_hits;
                if (ia.unservable) {
                    pipeline_diag("Draw skipped: IA slot %u has no backend "
                                  "vertex stream", ia.unservable_slot);
                    return false;
                }
                attributes_in_use = &ia.attributes;
                per_instance = ia.per_instance;
                step_rates = ia.step_rates;
                inferred = ia.inferred;
            } else {
                if (ia_memo) ++scratch.r4.ia_misses;
                unsigned location = 0;
                for (usize i = 0; i < layout->elements.size(); ++i) {
                    const auto& el = layout->elements[i];
                    unsigned shader_location = location;
                    u8 shader_component_type = 3u;
                    if (!el.semantic_name.empty() &&
                        !vs->input_signature.empty()) {
                        bool matched = false;
                        for (const auto& sig : vs->input_signature) {
                            if (sig.semantic_index == el.semantic_index &&
                                semantic_names_equal(sig.semantic_name,
                                                     el.semantic_name)) {
                                shader_location = sig.register_num;
                                shader_component_type = sig.component_type;
                                matched = true;
                                break;
                            }
                        }
                        if (!matched) continue;
                    }
                    const u8 stream = el.input_slot < d3d11::VERTEX_BUFFER_SLOTS
                        ? layout->backend_stream[el.input_slot]
                        : InputLayout::kNoBackendStream;
                    if (stream == InputLayout::kNoBackendStream) {
                        // Only when a layout feeds the shader from more distinct
                        // IA slots than the backend has streams. The binding is
                        // recorded and reads back; the draw cannot fetch it.
                        static std::once_flag once;
                        std::call_once(once, [&] {
                            std::fprintf(stderr,
                                         "[vitreo] UNIMPLEMENTED d3d11!Draw: input "
                                         "layout reads IA slot %u, but its slots "
                                         "need more vertex streams than Metal "
                                         "can bind (%u)\n",
                                         el.input_slot,
                                         ::vitreo::graphics::BACKEND_BINDABLE_VERTEX_STREAMS);
                        });
                        pipeline_diag("Draw skipped: IA slot %u has no backend "
                                      "vertex stream", el.input_slot);
                        if (ia_memo) {  // keep the refusal too
                            ia.valid = true;
                            ia.vs_serial = vs->serial;
                            ia.unservable = true;
                            ia.unservable_slot = el.input_slot;
                        }
                        return false;
                    }
                    ::vitreo::graphics::BackendVertexAttribute attr{};
                    attr.shader_location = shader_location;
                    ++location;
                    attr.offset = el.aligned_byte_offset;
                    attr.buffer_index = stream;
                    attr.format = d3d11::vertex_format_from_dxgi(el.format);
                    attr.storage_component_type =
                        d3d11::vertex_storage_component_type(el.format);
                    attr.shader_component_type = shader_component_type == 1u
                        ? ::vitreo::graphics::BackendVertexComponentType::UInt
                        : shader_component_type == 2u
                            ? ::vitreo::graphics::BackendVertexComponentType::SInt
                            : ::vitreo::graphics::BackendVertexComponentType::Float;
                    attributes_built.push_back(attr);
                    if (el.input_slot_class == 1) {
                        // 0 is a real rate: the slot never steps (D3D11.3 8.3.1).
                        per_instance[stream] = true;
                        step_rates[stream] = el.instance_data_step_rate;
                    }
                    const unsigned end =
                        attr.offset + d3d11::vertex_format_stride(attr.format);
                    if (end > inferred[stream]) {
                        inferred[stream] = end;
                    }
                }
                if (ia_memo) {
                    const auto same_attr =
                        [](const ::vitreo::graphics::BackendVertexAttribute& a,
                           const ::vitreo::graphics::BackendVertexAttribute& b) {
                            return a.shader_location == b.shader_location &&
                                   a.offset == b.offset &&
                                   a.format == b.format &&
                                   a.buffer_index == b.buffer_index &&
                                   a.storage_component_type ==
                                       b.storage_component_type &&
                                   a.shader_component_type ==
                                       b.shader_component_type;
                        };
                    if (ia_verify && ia.valid &&
                        ia.vs_serial == vs->serial &&
                        (ia.unservable ||
                         ia.attributes.size() != attributes_built.size() ||
                         !std::equal(attributes_built.begin(),
                                     attributes_built.end(),
                                     ia.attributes.begin(), same_attr) ||
                         ia.per_instance != per_instance ||
                         ia.step_rates != step_rates ||
                         ia.inferred != inferred)) {
                        std::fprintf(stderr,
                                     "[r4] VERIFY FAILED: the memoised input "
                                     "assembly differs from the recomputed "
                                     "one\n");
                        std::abort();
                    }
                    ia.valid = true;
                    ia.vs_serial = vs->serial;
                    ia.unservable = false;
                    ia.attributes = attributes_built;
                    ia.per_instance = per_instance;
                    ia.step_rates = step_rates;
                    ia.inferred = inferred;
                }
            }
            if (ia_memo && d3d11::draw_memo::count_tick(scratch.r4.ia_hits +
                                                         scratch.r4.ia_misses)) {
                std::fprintf(stderr, "[r4] ia-memo hits=%llu misses=%llu\n",
                             static_cast<unsigned long long>(scratch.r4.ia_hits),
                             static_cast<unsigned long long>(scratch.r4.ia_misses));
            }
            // ---- end of the memo
            for (unsigned slot = 0; slot < strides.size(); ++slot) {
                // A slot the layout reads that the guest bound with stride 0
                // is a constant stream (IASetVertexBuffers accepts 0): every
                // vertex and instance reads the element at the offset.
                // Inferring a stride from the layout would make each instance
                // step through the buffer instead: a per-draw instance offset
                // stream would hand every instance another mesh's data.
                if (strides[slot] == 0 && inferred[slot] != 0) {
                    constant_slots[slot] = true;
                }
                // A slot the layout reads with no buffer bound is a buffer
                // of size 0 (D3D11.3 8.19.2): every fetch is out of bounds
                // and returns 0. The draw binds zeros there, read as a
                // constant stream (measured: d3d11_a07_ia_probe `B slot1
                // unbound` fetches 0 for every instance).
                if (inferred[slot] != 0 && !vertex_slot_bound(slot)) {
                    constant_slots[slot] = true;
                }
                if (strides[slot] == 0) strides[slot] = inferred[slot];
            }
        }
    }
    if (is_geometry_output || is_tessellated) {
        // Pass C reads every vertex from the expansion buffer by vertex id,
        // and a patch draw's vertex function (the domain shader) reads its
        // control points from the hull kernel's buffers: no input layout, no
        // vertex streams. Matching the guest's layout against the domain
        // shader instead would "specialize" a record with no bytecode and
        // skip every patch-list draw whose layout has an integer element
        // (d3d11_a07_ia_probe `D patchlist`).
        attributes_built.clear();
        attributes_in_use = &attributes_built;
        strides.fill(0);
        per_instance.fill(false);
        step_rates.fill(0);
        constant_slots.fill(false);
    }
    if (strides[0] == 0) strides[0] = 16;
    const unsigned stride = strides[0];
    d.vb_memo = vb_memo;
    d.attributes_in_use = attributes_in_use;
    d.input_layout = input_layout;
    d.stride = stride;
    return true;
}

/// The bound blend state per render target.
void D3D11Manager::draw_blend_state(DrawExec& d) {
    ContextState& state = d.state;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    auto& color_formats = d.color_formats;
    auto& color_view_formats = d.color_view_formats;
    const bool color0_bound = d.color0_bound;
    auto& blend_enabled = d.blend_enabled;
    auto& src_blend = d.src_blend;
    auto& dst_blend = d.dst_blend;
    auto& write_masks = d.write_masks;
    auto& blend_enables = d.blend_enables;
    auto& source_blends = d.source_blends;
    auto& destination_blends = d.destination_blends;
    auto& blend_operations = d.blend_operations;
    auto& source_blends_alpha = d.source_blends_alpha;
    auto& destination_blends_alpha = d.destination_blends_alpha;
    auto& blend_operations_alpha = d.blend_operations_alpha;
    auto& independent_blend = d.independent_blend;
    auto& alpha_to_coverage = d.alpha_to_coverage;
    auto& write_mask = d.write_mask;
    if (state.blend_state != 0) {
        auto blend = m_blend_states.find_live(state.blend_state);
        if (blend != nullptr) {
            independent_blend =
                blend->desc.independent_blend_enable != 0;
            // D3D11.3 17.18: from o0.a, and disabled when the pixel shader
            // writes oMask. Metal takes the alpha of the colour(0) output of
            // a float attachment 0; with none bound, the coverage cannot be
            // formed from it.
            alpha_to_coverage =
                blend->desc.alpha_to_coverage_enable != 0 &&
                !pixel_shader_disabled && !ps->writes_coverage;
            if (alpha_to_coverage &&
                (!color0_bound ||
                 ::vitreo::graphics::is_integer_format(color_formats[0]))) {
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED d3d11!Draw: "
                                 "AlphaToCoverageEnable without a float "
                                 "render target 0\n");
                }
                alpha_to_coverage = false;
            }
            blend_enabled = blend->desc.blend_enable[0] != 0;
            src_blend =
                blend_factor_from_d3d11(blend->desc.src_blend[0]);
            dst_blend =
                blend_factor_from_d3d11(blend->desc.dest_blend[0]);
            write_mask =
                blend->desc.render_target_write_mask[0] & 0xFu;
            write_masks.fill(write_mask);
            if (blend->desc.independent_blend_enable != 0) {
                for (u32 slot = 0; slot < write_masks.size(); ++slot) {
                    write_masks[slot] =
                        blend->desc.render_target_write_mask[slot] & 0xFu;
                }
            }
            for (u32 slot = 0; slot < blend_enables.size(); ++slot) {
                const u32 source_slot = independent_blend ? slot : 0;
                blend_enables[slot] =
                    blend->desc.blend_enable[source_slot] != 0;
                source_blends[slot] = blend_factor_from_d3d11(
                    blend->desc.src_blend[source_slot]);
                destination_blends[slot] = blend_factor_from_d3d11(
                    blend->desc.dest_blend[source_slot]);
                blend_operations[slot] = blend_operation_from_d3d11(
                    blend->desc.blend_op[source_slot]);
                source_blends_alpha[slot] = blend_factor_from_d3d11(
                    blend->desc.src_blend_alpha[source_slot]);
                destination_blends_alpha[slot] = blend_factor_from_d3d11(
                    blend->desc.dest_blend_alpha[source_slot]);
                blend_operations_alpha[slot] = blend_operation_from_d3d11(
                    blend->desc.blend_op_alpha[source_slot]);
            }
        }
    }

    // A B8G8R8X8 render target is BGRA8 storage whose fourth byte is not a
    // component: the output merger never writes it, and a blend reads the
    // missing destination alpha as 1 (D3D11.3 functional spec §19.1), so
    // DEST_ALPHA is one, INV_DEST_ALPHA and SRC_ALPHA_SAT (min(As, 1 - Ad))
    // are ZERO for the colour channels.
    for (u32 slot = 0; slot < color_view_formats.size(); ++slot) {
        if (!d3d11::render_target_has_no_alpha(color_view_formats[slot])) {
            continue;
        }
        const auto opaque_destination = [](::vitreo::graphics::BackendBlendFactor f) {
            using F = ::vitreo::graphics::BackendBlendFactor;
            switch (f) {
            case F::DestinationAlpha: return F::One;
            case F::OneMinusDestinationAlpha: return F::Zero;
            case F::SourceAlphaSaturated: return F::Zero;
            default: return f;
            }
        };
        independent_blend = true;
        write_masks[slot] &= ~0x8u;
        source_blends[slot] = opaque_destination(source_blends[slot]);
        destination_blends[slot] =
            opaque_destination(destination_blends[slot]);
    }
}

/// The pipeline key (key-memo) and the context's pipeline for it,
/// created on first use. False when the draw is skipped.
bool D3D11Manager::draw_find_pipeline(DrawExec& d) {
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    ContextState& state = d.state;
    StatisticsDraw& statistics = d.statistics;
    const bool is_capture = d.is_capture;
    const bool is_mesh_geometry = d.is_mesh_geometry;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    VertexShader* const vs = d.vs;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    auto& color_formats = d.color_formats;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const bool attachmentless = d.attachmentless;
    const u32 vs_twins = d.vs_twins;
    const u32 vs_rgb32 = d.vs_rgb32;
    const u32 vs_ms1 = d.vs_ms1;
    const u32 vs_minmax = d.vs_minmax;
    const unsigned sample_count = d.sample_count;
    const std::string& fragment_source = *d.fragment_source;
    const ::vitreo::graphics::BackendPrimitiveClass input_class = d.input_class;
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* const attributes_in_use = d.attributes_in_use;
    auto& strides = d.strides;
    auto& per_instance = d.per_instance;
    auto& step_rates = d.step_rates;
    auto& constant_slots = d.constant_slots;
    const InputLayout* const input_layout = d.input_layout;
    const unsigned stride = d.stride;
    auto& blend_enabled = d.blend_enabled;
    auto& src_blend = d.src_blend;
    auto& dst_blend = d.dst_blend;
    auto& write_masks = d.write_masks;
    auto& blend_enables = d.blend_enables;
    auto& source_blends = d.source_blends;
    auto& destination_blends = d.destination_blends;
    auto& blend_operations = d.blend_operations;
    auto& source_blends_alpha = d.source_blends_alpha;
    auto& destination_blends_alpha = d.destination_blends_alpha;
    auto& blend_operations_alpha = d.blend_operations_alpha;
    auto& independent_blend = d.independent_blend;
    auto& alpha_to_coverage = d.alpha_to_coverage;
    auto& write_mask = d.write_mask;
    u64 pipeline_key = 0;
    // ---- key-memo (d3d11_draw_memo.hpp): the key's inputs are gathered
    // first and the key mixed from them only when they differ from the last
    // draw's -- the same inputs give the same key, so this needs no
    // invalidation at all. The mixing is a serial dependency chain over ~150
    // values; gathering and comparing them is not.
    constexpr usize kKeyInputs = 512;
    u64 key_inputs[kKeyInputs];
    usize key_input_count = 0;
    // Past the buffer (no layout reaches it: at most 32 elements), the
    // inputs go on here and the key is mixed without the memo.
    // One thread-local lookup per draw, not per input.
    static thread_local std::vector<u64> key_overflow_storage;
    std::vector<u64>& key_overflow = key_overflow_storage;
    key_overflow.clear();
    const auto mix = [&key_inputs, &key_input_count,
                      &key_overflow](u64 v) __attribute__((always_inline)) {
        if (key_input_count < kKeyInputs) [[likely]] {
            key_inputs[key_input_count] = v;
        } else {
            key_overflow.push_back(v);
        }
        ++key_input_count;
    };
    // A geometry-output pass's vertex source can be a per-draw copy; every
    // non-empty fragment source is shader-owned (or the static mask-only one).
    // The shaders' own sources carry their hash; variants go through the
    // memo. Same values either way: both are std::hash of the source.
    const auto own_hash = [](const std::string& msl,
                             d3d11::CopyableAtomic<u64>& memo) {
        u64 hash = memo.load();
        if (hash == 0) {
            hash = std::hash<std::string>{}(msl);
            memo.store(hash);
        }
        return hash;
    };
    mix(is_geometry_output ? msl_hash(*variant->vertex_msl,
                                      variant->vertex_msl_owned)
                           : own_hash(vs->msl_source,
                                      vs->msl_source_hash));
    mix(!pixel_shader_disabled && &fragment_source == &ps->msl_source
            ? own_hash(ps->msl_source, ps->msl_source_hash)
            : msl_hash(fragment_source, !fragment_source.empty()));
    mix(is_capture ? (variant->capture_relative ? 0x5C4A8u : 0x5C4A7u) +
                         (variant->capture_in_pass ? 0x100u : 0u)
        : is_mesh_geometry   ? 0x6E5B0u
        : is_geometry_output ? 0x6E0A7u
                             : 0u);
    // The vertex shader also captures its outputs (PIPELINE_STATISTICS).
    const bool statistics_capture = statistics.active;
    mix(statistics_capture ? 0x57A7C0u : 0u);
    mix(0xB0DE0000u | vs_twins);
    mix(0x3B320000ull | (static_cast<u64>(vs_rgb32) << 32));
    mix(0x5A510000ull | (static_cast<u64>(vs_ms1) << 32));
    mix(0x313A0000ull | (static_cast<u64>(vs_minmax) << 32));
    mix(blend_enabled ? 1u : 0u);
    mix(independent_blend ? 0x1B1u : 0u);
    mix(static_cast<u64>(src_blend));
    mix(static_cast<u64>(dst_blend));
    mix(write_mask);
    for (u32 slot = 0; slot < color_formats.size(); ++slot) {
        mix(static_cast<u64>(color_formats[slot]));
        mix(write_masks[slot]);
        mix(blend_enables[slot] ? 1u : 0u);
        mix(static_cast<u64>(source_blends[slot]));
        mix(static_cast<u64>(destination_blends[slot]));
        mix(static_cast<u64>(blend_operations[slot]));
        mix(static_cast<u64>(source_blends_alpha[slot]));
        mix(static_cast<u64>(destination_blends_alpha[slot]));
        mix(static_cast<u64>(blend_operations_alpha[slot]));
    }
    mix(sample_count);
    mix(attachmentless ? 0xA77AC4u : 0u);
    mix(0xC1A55000u | static_cast<u64>(input_class));
    if (is_tessellated) {
        mix(0x7E550000u | (static_cast<u64>(variant->tess_partition) << 8) |
            (variant->tess_clockwise ? 1u : 0u));
        mix(variant->tess_max_factor);
    }
    mix(depth != nullptr ? 1u : 0u);
    const ::vitreo::graphics::PixelFormat depth_format =
        depth != nullptr ? depth->desc().pixel_format
                         : ::vitreo::graphics::PixelFormat::Unknown;
    mix(0xDF000000u | static_cast<u64>(depth_format));
    mix(alpha_to_coverage ? 0xA2C1u : 0u);
    mix(stride);
    for (unsigned slot = 1; slot < strides.size(); ++slot) {
        mix(strides[slot]);
    }
    for (unsigned slot = 0; slot < strides.size(); ++slot) {
        mix(per_instance[slot] ? 1u : 0u);
        mix(step_rates[slot]);
        mix(constant_slots[slot] ? 0xC0u : 0u);
    }
    for (const auto& attr : *attributes_in_use) {
        mix(attr.shader_location);
        mix(attr.offset);
        mix(static_cast<u64>(attr.format));
        mix(attr.buffer_index);
        mix(static_cast<u64>(attr.storage_component_type));
        mix(static_cast<u64>(attr.shader_component_type));
    }

    {
        const auto mix_key = [&] {
            u64 key = 0;
            const auto one = [&key](u64 v) {
                key ^= v + 0x9E3779B97F4A7C15ULL + (key << 6) + (key >> 2);
            };
            for (usize i = 0; i < key_input_count && i < kKeyInputs; ++i) {
                one(key_inputs[i]);
            }
            for (const u64 v : key_overflow) one(v);
            return key;
        };
        const bool fits = key_input_count <= kKeyInputs;
        const bool key_memo =
            fits && scratch.memo_on(d3d11::draw_memo::Part::KeyMemo);
        KeyMemo& km = scratch.key_memo;
        const bool same =
            key_memo && km.valid && km.count == key_input_count &&
            (d3d11::draw_memo::ignore_keys() ||
             std::memcmp(km.inputs.data(), key_inputs,
                         key_input_count * sizeof(u64)) == 0);
        if (same) {
            ++scratch.r4.key_hits;
            pipeline_key = km.key;
            if (d3d11::draw_memo::verify() &&
                !d3d11::draw_memo::ignore_keys() && mix_key() != km.key) {
                std::fprintf(stderr, "[r4] VERIFY FAILED: the memoised "
                                     "pipeline key differs\n");
                std::abort();
            }
        } else {
            pipeline_key = mix_key();
            if (key_memo) {
                ++scratch.r4.key_misses;
                km.valid = true;
                km.count = key_input_count;
                std::memcpy(km.inputs.data(), key_inputs,
                            key_input_count * sizeof(u64));
                km.key = pipeline_key;
            }
        }
        if (key_memo &&
            d3d11::draw_memo::count_tick(scratch.r4.key_hits + scratch.r4.key_misses)) {
            std::fprintf(stderr, "[r4] key-memo hits=%llu misses=%llu\n",
                         static_cast<unsigned long long>(scratch.r4.key_hits),
                         static_cast<unsigned long long>(scratch.r4.key_misses));
        }
    }
    // ---- end of the memo
    const bool pulling_layout = input_layout != nullptr &&
                                input_layout->vertex_pulling &&
                                !is_geometry_output;
    const bool specialize_vertex_inputs = pulling_layout || std::any_of(
        attributes_in_use->begin(), attributes_in_use->end(),
        [](const auto& attr) {
            return (attr.format == ::vitreo::graphics::BackendVertexFormat::UInt1010102 &&
                    attr.shader_location < 32) ||
                   (attr.storage_component_type != attr.shader_component_type &&
                    attr.shader_location <
                        ::vitreo::graphics::DxbcTranslationOptions{}.vertex_input_component_types.size());
        });
    d.pipeline_key = pipeline_key;
    d.statistics_capture = statistics_capture;
    d.depth_format = depth_format;
    d.pulling_layout = pulling_layout;
    d.specialize_vertex_inputs = specialize_vertex_inputs;
    ::vitreo::graphics::BackendPipeline* pipeline = nullptr;
    const auto cached = state.pipelines.find(pipeline_key);
    if (cached != state.pipelines.end()) {
        pipeline = cached->second.get();
    } else {
        if (!draw_create_pipeline(d, pipeline)) return false;
    }
    d.pipeline = pipeline;
    return true;
}

/// A pipeline the context has not drawn with yet: the vertex source
/// specialized for the input layout, the descriptor, and the backend
/// compile (with the device lock given up when the draw may). False when
/// the draw is skipped.
bool D3D11Manager::draw_create_pipeline(DrawExec& d,
                                        ::vitreo::graphics::BackendPipeline*& pipeline) {
    const GuestAddr context = d.context;
    DrawVariant* const variant = d.variant;
    const bool guest_draw = d.guest_draw;
    ImmediateScratch& scratch = d.scratch;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool is_mesh_geometry = d.is_mesh_geometry;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    VertexShader*& vs = d.vs;
    PixelShader*& ps = d.ps;
    auto& color_formats = d.color_formats;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const ::vitreo::graphics::PixelFormat color_format = d.color_format;
    const bool attachmentless = d.attachmentless;
    const u32 vs_twins = d.vs_twins;
    const u32 vs_rgb32 = d.vs_rgb32;
    const u32 vs_ms1 = d.vs_ms1;
    const u32 vs_minmax = d.vs_minmax;
    const unsigned sample_count = d.sample_count;
    const std::string& fragment_source = *d.fragment_source;
    const ::vitreo::graphics::BackendPrimitiveClass input_class = d.input_class;
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* const attributes_in_use = d.attributes_in_use;
    auto& strides = d.strides;
    auto& per_instance = d.per_instance;
    auto& step_rates = d.step_rates;
    auto& constant_slots = d.constant_slots;
    const unsigned stride = d.stride;
    auto& blend_enabled = d.blend_enabled;
    auto& src_blend = d.src_blend;
    auto& dst_blend = d.dst_blend;
    auto& write_masks = d.write_masks;
    auto& blend_enables = d.blend_enables;
    auto& source_blends = d.source_blends;
    auto& destination_blends = d.destination_blends;
    auto& blend_operations = d.blend_operations;
    auto& source_blends_alpha = d.source_blends_alpha;
    auto& destination_blends_alpha = d.destination_blends_alpha;
    auto& blend_operations_alpha = d.blend_operations_alpha;
    auto& independent_blend = d.independent_blend;
    auto& alpha_to_coverage = d.alpha_to_coverage;
    auto& write_mask = d.write_mask;
    const u64 pipeline_key = d.pipeline_key;
    const bool statistics_capture = d.statistics_capture;
    const ::vitreo::graphics::PixelFormat depth_format = d.depth_format;
    const bool pulling_layout = d.pulling_layout;
    const bool specialize_vertex_inputs = d.specialize_vertex_inputs;
    std::string vertex_source = is_geometry_output ? *variant->vertex_msl
                                               : vs->msl_source;
    ::vitreo::graphics::DxbcTranslationOptions translation_options{};
    // Vertex pulling: every element is fetched by the shader from the
    // pull table (stream = slot), converted from its format.
    bool pull_failed = false;
    for (const auto& attr : *attributes_in_use) {
        if (!pulling_layout) break;
        ::vitreo::graphics::VertexPullElement pulled{};
        if (attr.shader_location >= translation_options.vertex_pull.size() ||
            !d3d11::vertex_pull_format_of_backend(attr.format, pulled)) {
            pull_failed = true;
            break;
        }
        pulled.slot = static_cast<u8>(attr.buffer_index);
        pulled.offset = attr.offset;
        pulled.per_instance = per_instance[attr.buffer_index];
        pulled.step_rate =
            pulled.per_instance ? step_rates[attr.buffer_index] : 0u;
        translation_options.vertex_pulling = true;
        translation_options.vertex_pull[attr.shader_location] = pulled;
    }
    if (pull_failed) {
        pipeline_diag("Draw skipped: an element cannot be vertex-pulled");
        return false;
    }
    for (const auto& attr : *attributes_in_use) {
        if (pulling_layout) break;
        // R10G10B10A2_UINT: fetched normalized, restored in the shader.
        if (attr.format == ::vitreo::graphics::BackendVertexFormat::UInt1010102 &&
            attr.shader_location < 32) {
            translation_options.vertex_input_unpack_uint1010102 |=
                1u << attr.shader_location;
            continue;
        }
        if (attr.storage_component_type == attr.shader_component_type ||
            attr.shader_location >=
                translation_options.vertex_input_component_types.size()) {
            continue;
        }
        translation_options
            .vertex_input_component_types[attr.shader_location] =
            attr.storage_component_type ==
                    ::vitreo::graphics::BackendVertexComponentType::UInt
                ? 1u
                : attr.storage_component_type ==
                          ::vitreo::graphics::BackendVertexComponentType::SInt
                    ? 2u : 3u;
    }
    // The capture variant is the same translation with one option more:
    // the vertex shader also writes every output into the capture buffer.
    translation_options.capture_vertex_outputs_to_buffer = is_capture;
    translation_options.capture_draw_relative =
        (is_capture && variant->capture_relative) || statistics_capture;
    translation_options.capture_rasterized_vertex_outputs =
        statistics_capture;
    translation_options.border_twin_samplers = vs_twins;
    translation_options.rgb32_buffer_srvs = vs_rgb32;
    translation_options.single_sample_ms_srvs = vs_ms1;
    translation_options.minmax_samplers = vs_minmax;
    translation_options.guard_buffer_bounds = true;
    translation_options.guard_constant_buffers = true;
    translation_options.typed_buffer_bias = true;
    translation_options.fixed_function_push = true;
    if (specialize_vertex_inputs || is_capture || statistics_capture ||
        vs_twins != 0 || vs_rgb32 != 0 || vs_ms1 != 0 || vs_minmax != 0) {
        const auto container = ::vitreo::graphics::parse_dxbc(
            vs->bytecode.data(), vs->bytecode.size());
        // A descriptor-table shader's twins follow the sixteen s# in its
        // sampler table (sync_descriptor_tables).
        if (vs->binding_layout.uses_descriptor_tables) {
            translation_options.border_twin_binding_base =
                d3d11::SAMPLER_SLOTS;
        }
        const auto spirv = ::vitreo::graphics::translate_dxbc_to_spirv(
            container, translation_options);
        // The same binding model as the shader's first compile: a vertex
        // shader whose b#/t# exceed the flat windows is compiled with
        // descriptor tables, and a flat recompile here would put cb4 at
        // buffer 6 on top of t0 ("cannot reserve 'buffer' resource location
        // at index 6"), so the specialised draw would never run.
        ::vitreo::graphics::MslCompileOptions msl_options = msl_options_for(
            spirv.valid() ? shader_binding_layout(spirv)
                          : d3d11::ShaderBindingLayout{},
            /*is_compute=*/false);
        raise_msl_version_for_typed_uav_atomics(msl_options, spirv);
        const auto compiled = spirv.valid()
            ? ::vitreo::graphics::compile_spirv_to_msl(
                  spirv.spirv.data(), spirv.spirv.size(),
                  ::vitreo::graphics::ShaderStage::Vertex, msl_options)
            : ::vitreo::graphics::CompiledShader{};
        if (!compiled.valid()) {
            pipeline_diag(
                "Draw skipped: vertex input-layout specialization failed "
                "(%s)",
                spirv.valid() ? "SPIR-V to MSL" : spirv.failure.c_str());
            return false;
        }
        vertex_source = compiled.msl_text();
    }
    ::vitreo::graphics::BackendPipelineDesc desc{};
    desc.vertex_shader_msl = std::move(vertex_source);
    desc.fragment_shader_msl = fragment_source;
    // The vertex function is the VS -- or the DS of a tessellated draw,
    // whose record execute_tessellation swapped in -- unless this is the
    // geometry pass-through, which is generated and does no arithmetic.
    if (!is_geometry_output && vs != nullptr) {
        desc.vertex_math_mode = math_mode_for_dxbc(vs->bytecode);
        // The position is [[invariant]] in every translated vertex
        // function (dxbc_to_spirv_signature.cpp): a depth prepass and a
        // later pass must agree bit for bit, as they do on D3D.
        desc.preserve_invariance = true;
    }
    if (ps != nullptr) {
        desc.fragment_math_mode = math_mode_for_dxbc(ps->bytecode);
    }
    // SPIRV-Cross renames `main` to `main0` for MSL.
    desc.vertex_entry_point =
        is_geometry_output ? ::vitreo::graphics::kGsPassthroughEntryPoint : "main0";
    desc.fragment_entry_point = "main0";
    // A pulling vertex shader has no stage-in.
    if (!pulling_layout) desc.vertex_attributes = *attributes_in_use;
    desc.vertex_buffer_strides = strides;
    desc.vertex_buffer_per_instance = per_instance;
    desc.vertex_buffer_step_rates = step_rates;
    desc.vertex_buffer_constant = constant_slots;
    desc.vertex_stride = stride;
    desc.color_format = color_format;
    desc.color_formats = color_formats;
    desc.sample_count = sample_count;
    desc.attachmentless = attachmentless;
    desc.input_primitive_class = input_class;
    if (is_tessellated) {
        desc.tessellation = true;
        desc.tessellation_partition = variant->tess_partition;
        desc.tessellation_clockwise = variant->tess_clockwise;
        desc.tessellation_max_factor = variant->tess_max_factor;
    }
    desc.depth_attachment = depth != nullptr;
    desc.depth_format = depth_format;
    desc.alpha_to_coverage = alpha_to_coverage;
    desc.blend_enabled = blend_enabled;
    desc.source_blend = src_blend;
    desc.destination_blend = dst_blend;
    desc.blend_operation = blend_operations[0];
    desc.source_blend_alpha = source_blends_alpha[0];
    desc.destination_blend_alpha = destination_blends_alpha[0];
    desc.blend_operation_alpha = blend_operations_alpha[0];
    desc.independent_blend_enabled = independent_blend;
    desc.blend_enabled_targets = blend_enables;
    desc.source_blends = source_blends;
    desc.destination_blends = destination_blends;
    desc.blend_operations = blend_operations;
    desc.source_blends_alpha = source_blends_alpha;
    desc.destination_blends_alpha = destination_blends_alpha;
    desc.blend_operations_alpha = blend_operations_alpha;
    desc.color_write_mask = write_mask;
    desc.color_write_masks = write_masks;
    desc.rasterization_enabled = !is_capture;
    desc.cache_key = pipeline_key;
    // desc owns copies of everything the compile reads (MetalDevice is
    // thread-safe; its function cache has its own lock), so the lock can
    // go for it. Another thread's create may rehash a map meanwhile:
    // the shader iterators are taken again after.
    std::unique_ptr<::vitreo::graphics::BackendPipeline> created;
    if (is_mesh_geometry) {
        // One library holds the object and mesh functions; no input
        // assembler. A pipeline that cannot be built is remembered, and
        // the draw falls back to three-pass (geometry_mesh_draw's caller).
        if (scratch.gs_mesh_refused.contains(pipeline_key)) {
            variant->mesh_refused = true;
            return false;
        }
        ::vitreo::graphics::BackendMeshPipelineDesc mesh_desc{};
        mesh_desc.render = desc;
        mesh_desc.render.vertex_attributes.clear();
        mesh_desc.render.vertex_stride = 0;
        mesh_desc.render.vertex_buffer_strides = {};
        mesh_desc.render.vertex_math_mode =
            math_mode_for_dxbc(m_geometry_shaders.contains(state.geometry_shader)
                                   ? m_geometry_shaders.at(state.geometry_shader).bytecode
                                   : std::vector<u8>{});
        mesh_desc.object_entry_point = ::vitreo::graphics::kGsMeshObjectEntryPoint;
        mesh_desc.mesh_entry_point = ::vitreo::graphics::kGsMeshEntryPoint;
        mesh_desc.threads_per_object_threadgroup = 1;
        mesh_desc.threads_per_mesh_threadgroup = variant->mesh_threads;
        mesh_desc.payload_bytes = ::vitreo::graphics::kMeshPayloadBytes;
        {
            const PureWorkUnlock unlocked(
                *this, guest_draw && draw_compile_may_release_lock(context));
            created = m_backend.create_mesh_pipeline(mesh_desc);
        }
        if (!created || !created->valid()) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                std::fprintf(stderr, "[vitreo] mesh pipeline refused: "
                                     "geometry shader drawn three-pass\n");
            }
            scratch.gs_mesh_refused.insert(pipeline_key);
            variant->mesh_refused = true;
            return false;
        }
    } else
    {
        const PureWorkUnlock unlocked(
            *this, guest_draw && draw_compile_may_release_lock(context));
        // Learn, CreateVertexShader and the draws: nothing lets a guest see
        // when its shaders finish compiling, so the draw is recorded now and
        // waits for them when it is encoded.
        desc.deferred_compile = true;
        created = m_backend.create_pipeline(desc);
    }
    vs = m_vertex_shaders.find_live(state.vertex_shader);
    ps = m_pixel_shaders.find_live(state.pixel_shader);
    if (!created || !created->valid()) {
        pipeline_diag(
            "Draw skipped: create_pipeline failed attrs=%zu stride=%u",
            attributes_in_use->size(), stride);
        for (const auto& a : *attributes_in_use) {
            pipeline_diag("  attr loc=%u off=%u fmt=%u", a.shader_location,
                          a.offset, static_cast<unsigned>(a.format));
        }
        return false;
    }
    pipeline = created.get();
    state.pipelines.emplace(pipeline_key, std::move(created));
    return true;
}

/// The sample-position rules and both stages' push-constant blocks.
void D3D11Manager::draw_push_constants(DrawEmit& e) {
    DrawExec& d = e.d;
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool capture_offscreen = d.capture_offscreen;
    const bool line_quad_pass = d.line_quad_pass;
    const bool attachmentless = d.attachmentless;
    const u32 forced_sample_count = d.forced_sample_count;
    const u32 ps_twins = d.ps_twins;
    const u32 vs_twins = d.vs_twins;
    const unsigned sample_count = d.sample_count;
    const ::vitreo::graphics::BackendPrimitiveClass input_class = d.input_class;
    auto& fragment_push = e.fragment_push;
    auto& vertex_push = e.vertex_push;
    using PushConstants = DrawEmit::PushConstants;
    // ---- native-state: name prebuilt sampler / depth-stencil states.
    const bool native_states = ::vitreo::graphics::delta_record::active(
        ::vitreo::graphics::delta_record::Part::NativeState);
    // D3D11.3 3.5.6.2-3 (D3D11_OPTIONS.MultisampleRTVWithForcedSampleCountOne):
    // ForcedSampleCount 1 on a multisampled target rasterizes the single
    // sample at the pixel centre -- "If a rendered primitive covers any
    // samples in the ForcedSampleCount sample pattern, the pixel is a
    // candidate" -- and a candidate writes every output sample in the
    // SampleMask. The pass puts every Metal sample at the centre; the pixel
    // shader then sees one rasterizer sample (sampleinfo / samplepos on
    // `rasterizer`, SV_Coverage). Measured: d3d11_fl111_probe
    // "forced rt forced=1 samples=4".
    const bool centre_forced_sample =
        !attachmentless && !capture_offscreen && forced_sample_count == 1 &&
        sample_count > 1 && m_backend.supports_programmable_sample_positions();
    // Aliased lines (and WIREFRAME edges) and alpha-antialiased lines are
    // rasterized once per pixel, at its centre, writing every sample of a
    // multisampled target (measured on WARP: the 4x grids of
    // d3d11_view_line_probe [line] "aliased" and "alpha-AA" equal the 1x
    // ones); Metal covers a line per sample. With every sample at the
    // centre each sample sees the one-sample answer. Quadrilateral lines
    // keep the standard pattern: they are ordinary triangles (3.4.5).
    bool per_pixel_lines = false;
    if (!attachmentless && !capture_offscreen && sample_count > 1 &&
        !centre_forced_sample &&
        m_backend.supports_programmable_sample_positions()) {
        if (line_quad_pass) {
            per_pixel_lines = variant->line_coverage_alpha;
        } else if (line_rasterization_mode(state) == 0) {
            bool wireframe = false;
            if (const auto rs = m_rasterizer_states.find_live(state.rasterizer_state);
                state.rasterizer_state != 0 &&
                rs != nullptr) {
                wireframe = rs->desc.fill_mode == 2u;
            }
            per_pixel_lines =
                input_class == ::vitreo::graphics::BackendPrimitiveClass::Line ||
                (wireframe &&
                 input_class == ::vitreo::graphics::BackendPrimitiveClass::Triangle);
        }
    }
    // b# windows (D3D11.3 7.5): the vertex stage is the VS, or the DS whose
    // registers execute_tessellation swapped into the vertex slots.
    const auto push_words = [](PushConstants& push) {
        return std::span<u32>(reinterpret_cast<u32*>(&push),
                              sizeof(PushConstants) / sizeof(u32));
    };
    fill_constant_buffer_limits(push_words(vertex_push),
                                state.vertex_constant_buffers,
                                state.vertex_constant_first,
                                state.vertex_constant_count);
    fill_constant_buffer_limits(push_words(fragment_push),
                                state.pixel_constant_buffers,
                                state.pixel_constant_first,
                                state.pixel_constant_count);
    // sampleinfo / samplepos on `rasterizer` (D3D11.3 22.4.21/22).
    fragment_push.rasterizer_sample_count =
        centre_forced_sample ? 1u : sample_count;
    if (is_capture) vertex_push.instance_id_bias = variant->instance_id_bias;
    // The vertex stage is the VS, or the DS of a tessellated draw (whose
    // bindings execute_tessellation swapped into the vertex slots).
    // The size table's t# entries come from the stage summaries (re-fetched:
    // a nested execute_draw may have rebuilt them since the masks above).
    {
        const auto& ps_sizes =
            srv_stage_summary(scratch, 0, state.pixel_shader_resources).buffer_size_words;
        std::copy_n(ps_sizes.begin(), ::vitreo::graphics::kGuardSizeSrvSlots,
                    fragment_push.buffer_size_words.begin());
        const auto& vs_sizes =
            srv_stage_summary(scratch, 1, state.vertex_shader_resources).buffer_size_words;
        std::copy_n(vs_sizes.begin(), ::vitreo::graphics::kGuardSizeSrvSlots,
                    vertex_push.buffer_size_words.begin());
    }
    for (u32 slot = 0; slot < ::vitreo::graphics::kGuardSizeUavSlots &&
                       slot < state.output_merger_unordered_access_views.size();
         ++slot) {
        const GuestAddr address = state.output_merger_unordered_access_views[slot];
        fragment_push.buffer_size_words[::vitreo::graphics::kGuardSizeSrvSlots + slot] =
            d.ps != nullptr && d.ps->binding_layout.legacy_atomic_uav(slot)
                ? legacy_atomic_uav_binding(address, d.ps->binding_layout, slot).count
                : uav_buffer_size_words(address);
    }
    // The s# part of the push block, from each stage's memoised summary
    // (sampler_stage_summary): border-twin colours, MipLODBias for every
    // sampling instruction of the stage (D3D11.3 7.18.11, 22.4.18/20 -- the
    // translator adds it in the shader, whatever the binding mode, since a
    // Metal sampler has no bias), the point-mip masks and the MINIMUM_ /
    // MAXIMUM_ samplers' state. Fetched here rather than held from above: a
    // nested execute_draw may have rebuilt the memo entry in between.
    const auto apply_samplers = [](PushConstants& push, u32 twins,
                                   const SamplerStageSummary& sum) {
        for (u32 slot = 0; slot < kD3D11SamplerSlotCount; ++slot) {
            if ((twins & (1u << slot)) != 0) {
                const auto& colour = sum.border_colour[slot];
                std::copy(colour.begin(), colour.end(),
                          slot < 8 ? push.border[slot].begin()
                                   : push.border_high[slot - 8].begin());
            }
            push.lod_bias[slot] = sum.lod_bias[slot];
        }
        push.point_mip_mask = sum.point_mip;
        push.minmax_samplers = sum.minmax_entry;
        push.point_mip_nudge_mask = sum.point_mip_nudge;
    };
    apply_samplers(fragment_push, ps_twins,
                   sampler_stage_summary(scratch, 0, state.pixel_samplers));
    apply_samplers(vertex_push, vs_twins,
                   sampler_stage_summary(scratch, 1, state.vertex_samplers));
    e.native_states = native_states;
    e.centre_forced_sample = centre_forced_sample;
    e.per_pixel_lines = per_pixel_lines;
}

/// The call's pipeline, vertex streams, index buffer and counts. False
/// when the draw is skipped.
bool D3D11Manager::draw_vertex_streams(DrawEmit& e) {
    DrawExec& d = e.d;
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    const u32 instance_count = d.instance_count;
    const u32 first_instance = d.first_instance;
    const u32 indirect_offset = d.indirect_offset;
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const ::vitreo::graphics::BackendBuffer* const indirect_buffer = d.indirect_buffer;
    const bool indirect = d.indirect;
    StatisticsDraw& statistics = d.statistics;
    const bool is_capture = d.is_capture;
    const std::shared_ptr<::vitreo::graphics::BackendBuffer>& pixel_statistics = d.pixel_statistics;
    const ResolvedVbs* const vb_memo = d.vb_memo;
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* const attributes_in_use = d.attributes_in_use;
    auto& strides = d.strides;
    auto& per_instance = d.per_instance;
    auto& step_rates = d.step_rates;
    auto& constant_slots = d.constant_slots;
    auto& stream_slot = d.stream_slot;
    const bool statistics_capture = d.statistics_capture;
    ::vitreo::graphics::BackendPipeline* const pipeline = d.pipeline;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    call.pipeline = pipeline;
    call.blend_color = state.blend_factor;
    call.topology = topology_from_d3d11(state.primitive_topology);
    ::vitreo::graphics::BackendBuffer* vb = nullptr;
    if (vb_memo != nullptr) {
        vb = vb_memo->buffers[0];  // resolved once per stamp
    } else if (state.vertex_buffers[0] != 0) {
        auto buf = m_buffers.find_live(state.vertex_buffers[0]);
        if (buf != nullptr) vb = buf->backend.get();
    }
    // No vertex buffer is a legal draw, not a broken one: Microsoft Learn
    // (SV_VertexID) lets a vertex shader synthesise its vertices from the
    // index alone, with nothing bound to the input assembler. Engines draw
    // fullscreen passes that way, so skipping these would silently drop the
    // final composite and leave the window black.
    call.vertex_buffer = vb;
    call.vertex_buffer_offset = state.vertex_buffer_offsets[0];
    if (statistics_capture) {
        call.vertex_capture_buffer = statistics.capture.get();
        call.vertex_capture_buffer_offset = 0;
    }
    call.fragment_statistics_buffer = pixel_statistics.get();
    if (is_capture) {
        call.vertex_capture_buffer = variant->buffer;
        call.vertex_capture_buffer_offset = variant->offset;
        // Every vertex must run exactly once, whatever the guest's topology:
        // Metal skips the vertices of an incomplete primitive, and an
        // adjacency topology has no Metal equivalent at all (a 4-vertex
        // LINELIST_ADJ drawn as a triangle list ran three). Nothing is
        // rasterized, so points cost nothing.
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
    }
    if (vb != nullptr) {
        call.vertex_buffers[0] = vb;
        call.vertex_buffer_offsets[0] = state.vertex_buffer_offsets[0];
    }
    for (u32 stream = 1; stream < ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS;
         ++stream) {
        if (!::vitreo::graphics::vertex_stream_bindable(stream)) break;
        const u32 slot = stream_slot[stream];
        if (state.vertex_buffers[slot] == 0) continue;
        if (vb_memo != nullptr) {  // resolved once per stamp
            if (vb_memo->buffers[slot] == nullptr) continue;
            call.vertex_buffers[stream] = vb_memo->buffers[slot];
            call.vertex_buffer_offsets[stream] =
                state.vertex_buffer_offsets[slot];
            continue;
        }
        auto buf = m_buffers.find_live(state.vertex_buffers[slot]);
        if (buf == nullptr || !buf->backend) continue;
        call.vertex_buffers[stream] = buf->backend.get();
        call.vertex_buffer_offsets[stream] = state.vertex_buffer_offsets[slot];
    }
    // A declared attribute's unbound stream reads zeros (the pipeline made
    // it a constant stream, see vertex_slot_bound).
    for (const auto& attr : *attributes_in_use) {
        if (attr.buffer_index >= call.vertex_buffers.size() ||
            call.vertex_buffers[attr.buffer_index] != nullptr) {
            continue;
        }
        if (translating) {
            // The zeros are this context's scratch, which a command list
            // may outlive; and the relocated capture binds guest buffers.
            refuse_translation("an input slot the layout reads is unbound");
            return false;
        }
        if (!scratch.zero_vertex_buffer) {
            // Covers every element: a vertex structure is at most
            // D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES (2048) bytes.
            ::vitreo::graphics::BackendBufferDesc zero_desc{};
            zero_desc.byte_width = 4096;
            zero_desc.vertex_buffer = true;
            const std::vector<u8> zeros(zero_desc.byte_width, 0);
            scratch.zero_vertex_buffer =
                m_backend.create_buffer(zero_desc, zeros.data());
        }
        if (scratch.zero_vertex_buffer) {
            call.vertex_buffers[attr.buffer_index] = scratch.zero_vertex_buffer.get();
            call.vertex_buffer_offsets[attr.buffer_index] = 0;
            if (attr.buffer_index == 0) {
                call.vertex_buffer = scratch.zero_vertex_buffer.get();
                call.vertex_buffer_offset = 0;
            }
        }
    }
    for (const auto& attr : *attributes_in_use) {
        if (attr.buffer_index >= call.vertex_buffers.size() ||
            call.vertex_buffers[attr.buffer_index] == nullptr) {
            pipeline_reject_diag(
                "missing vertex slot=%u layout=0x%llx vs=0x%llx ps=0x%llx "
                "rt=0x%llx state=[0x%llx,0x%llx,0x%llx,0x%llx,"
                "0x%llx,0x%llx,0x%llx,0x%llx]",
                stream_slot[attr.buffer_index],
                static_cast<unsigned long long>(state.input_layout),
                static_cast<unsigned long long>(state.vertex_shader),
                static_cast<unsigned long long>(state.pixel_shader),
                static_cast<unsigned long long>(state.render_targets[0]),
                static_cast<unsigned long long>(state.vertex_buffers[0]),
                static_cast<unsigned long long>(state.vertex_buffers[1]),
                static_cast<unsigned long long>(state.vertex_buffers[2]),
                static_cast<unsigned long long>(state.vertex_buffers[3]),
                static_cast<unsigned long long>(state.vertex_buffers[4]),
                static_cast<unsigned long long>(state.vertex_buffers[5]),
                static_cast<unsigned long long>(state.vertex_buffers[6]),
                static_cast<unsigned long long>(state.vertex_buffers[7]));
            pipeline_diag(
                "Draw skipped: missing vertex buffer for input slot %u",
                stream_slot[attr.buffer_index]);
            return false;
        }
    }
    if (indexed) {
        auto ib = m_buffers.find_live(state.index_buffer);
        if (ib == nullptr || !ib->backend) {
            pipeline_reject_diag(
                "missing index buffer state=0x%llx exists=%u backend=%u",
                static_cast<unsigned long long>(state.index_buffer),
                ib != nullptr ? 1u : 0u,
                ib != nullptr && ib->backend ? 1u : 0u);
            pipeline_diag("DrawIndexed skipped: no index buffer");
            return false;
        }
        call.index_buffer = ib->backend.get();
        call.index_32bit = state.index_buffer_format == 42; // R32_UINT
        // A direct draw folds StartIndexLocation into the buffer offset. An
        // indirect one must not: StartIndexLocation is a member of the
        // GPU-written argument block, and the backend passes it through, so
        // folding a CPU-side copy in as well would apply it twice.
        call.index_buffer_offset =
            indirect
                ? state.index_buffer_offset
                : state.index_buffer_offset +
                      start_location * (call.index_32bit ? 4u : 2u);
        call.index_count = count;
        call.base_vertex = base_vertex;
        if (is_capture && variant->capture_indices != nullptr) {
            call.index_buffer = variant->capture_indices;
            call.index_32bit = true;
            call.index_buffer_offset = 0;
            call.index_count = variant->capture_index_count;
        }
    } else {
        call.first_vertex = start_location;
        call.vertex_count = count;
    }
    call.instance_count = instance_count;
    call.first_instance = first_instance;
    if (indirect_buffer != nullptr) {
        call.indirect.buffer = indirect_buffer;
        call.indirect.offset = indirect_offset;
    }

    // A capture pass runs instance k of an instanced draw alone, at the
    // draw's StartInstanceLocation with SV_InstanceID biased by k. Its
    // per-instance elements are StartInstanceLocation + k / step (D3D11.3
    // 8.3.1; a step of 0 never advances), which the slot's offset carries:
    // re-basing the instance instead would fetch element + k for every step.
    if (is_capture && variant->instance_id_bias != 0) {
        const u32 k = variant->instance_id_bias;
        for (u32 slot = 0; slot < ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS; ++slot) {
            if (!per_instance[slot] || constant_slots[slot] ||
                step_rates[slot] == 0 || call.vertex_buffers[slot] == nullptr ||
                call.vertex_buffers[slot] == scratch.zero_vertex_buffer.get()) {
                continue;
            }
            const u64 shift =
                static_cast<u64>(strides[slot]) * (k / step_rates[slot]);
            call.vertex_buffer_offsets[slot] += static_cast<unsigned>(shift);
            if (slot == 0) call.vertex_buffer_offset += static_cast<unsigned>(shift);
        }
    }
    return true;
}

/// The draw's index range scanned on the CPU: its largest index (cut
/// excluded) and whether the cut occurs. Null when the range's CPU copy
/// is not true to the GPU's.
const D3D11Manager::Buffer::IndexScan*
D3D11Manager::draw_scan_indices(DrawEmit& e) {
    DrawExec& d = e.d;
    const u32 count = d.count;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    Buffer* const ia_index_buffer = e.ia_index_buffer;
    const bool ia_wide = e.ia_wide;
    const u32 ia_cut = e.ia_cut;
    const u32 ia_first_index = e.ia_first_index;
    auto& translated_scan = e.translated_scan;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    // The index range's CPU copy, when it is true to the GPU's: not while a
    // GPU write is newer, and never for a buffer the GPU can write itself.
    const auto ia_indices_readable = [&]() {
        // D3D11_BIND_STREAM_OUTPUT (0x10) | D3D11_BIND_UNORDERED_ACCESS (0x80).
        constexpr u32 kGpuWritableBinds = 0x10u | 0x80u;
        return ia_index_buffer != nullptr && !ia_index_buffer->gpu_newer &&
               (ia_index_buffer->desc.bind_flags & kGpuWritableBinds) == 0 &&
               (static_cast<u64>(ia_first_index) + count) *
                       (ia_wide ? 4u : 2u) <=
                   ia_index_buffer->shadow.size();
    };
    // Largest index (cut excluded) and whether the cut occurs, cached per
    // range until the shadow changes.
    if (translating) {
        // The shadow, gpu_newer and the scan cache are the immediate
        // context's; only an IMMUTABLE buffer's bytes never change
        // (Learn, D3D11_USAGE) and the GPU never writes it, so only they
        // are read here -- into a scan of this draw's own, not the
        // shared cache.
        if (ia_index_buffer == nullptr) return nullptr;
        if (ia_index_buffer->desc.usage != D3D11_USAGE_IMMUTABLE) {
            refuse_translation("an index scan of a mutable buffer");
            return nullptr;
        }
        if (!ia_indices_readable()) return nullptr;
        const u8* base = ia_index_buffer->shadow.data() +
                         static_cast<usize>(ia_first_index) *
                             (ia_wide ? 4u : 2u);
        u32 largest = 0;
        bool cut = false;
        for (u32 i = 0; i < count; ++i) {
            u32 value = 0;
            std::memcpy(&value, base + usize{i} * (ia_wide ? 4u : 2u),
                        ia_wide ? 4u : 2u);
            const bool is_cut = value == ia_cut;
            cut |= is_cut;
            largest = std::max(largest, is_cut ? 0u : value);
        }
        translated_scan.first = ia_first_index;
        translated_scan.count = count;
        translated_scan.wide = ia_wide;
        translated_scan.has_cut = cut;
        translated_scan.max_index = largest;
        return &translated_scan;
    }
    if (!ia_indices_readable()) return nullptr;
    auto& scans = ia_index_buffer->index_scans;
    if (ia_index_buffer->index_scans_version !=
        ia_index_buffer->shadow_version) {
        scans.clear();
        ia_index_buffer->index_scans_version =
            ia_index_buffer->shadow_version;
    }
    // first < 2^32, count < 2^31 in practice; the stored fields decide.
    const u64 key = (static_cast<u64>(ia_first_index) << 32) ^
                    (static_cast<u64>(count) << 1) ^ (ia_wide ? 1u : 0u);
    if (const auto hit = scans.find(key); hit != scans.end() &&
        hit->second.first == ia_first_index &&
        hit->second.count == count && hit->second.wide == ia_wide) {
        return &hit->second;
    }
    constexpr usize kMaxScans = 1u << 16;
    if (scans.size() >= kMaxScans) scans.clear();
    Buffer::IndexScan scan{};
    scan.version = ia_index_buffer->shadow_version;
    scan.first = ia_first_index;
    scan.count = count;
    scan.wide = ia_wide;
    // Fixed-width loads: a width chosen per index is a memcpy call each.
    const u8* base = ia_index_buffer->shadow.data() +
                     static_cast<usize>(ia_first_index) *
                         (ia_wide ? 4u : 2u);
    u32 largest = 0;
    bool cut = false;
    if (ia_wide) {
        for (u32 i = 0; i < count; ++i) {
            u32 value;
            std::memcpy(&value, base + usize{i} * 4u, 4);
            cut |= value == 0xFFFFFFFFu;
            largest = std::max(largest, value == 0xFFFFFFFFu ? 0u : value);
        }
    } else {
        for (u32 i = 0; i < count; ++i) {
            u16 value;
            std::memcpy(&value, base + usize{i} * 2u, 2);
            cut |= value == 0xFFFFu;
            largest = std::max<u32>(largest, value == 0xFFFFu ? 0u : value);
        }
    }
    scan.has_cut = cut;
    scan.max_index = largest;
    return &(scans[key] = scan);
}

/// Input assembly Metal's own cannot express: adjacency topologies drawn
/// without a geometry shader and list cuts, as a host index stream.
/// False when the draw is skipped.
bool D3D11Manager::draw_assemble_indices(DrawEmit& e) {
    DrawExec& d = e.d;
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool indirect = d.indirect;
    const bool is_capture = d.is_capture;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    auto& ia_rewritten = e.ia_rewritten;
    auto& ia_index_stream = e.ia_index_stream;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    const auto ia_scan = [this, &e] { return draw_scan_indices(e); };
    // Input assembly Metal's own cannot express, for a direct draw whose
    // topology the vertex stage rasterizes (a geometry or tessellation
    // emulation assembles its own primitives from the capture):
    //  - an adjacency topology with no geometry shader draws only the
    //    primitive's own vertices; the adjacent ones exist for a GS (D3D11.3
    //    8.15; measured d3d11_a07_ia_probe `E *_ADJ no GS`);
    //  - the cut value inside a LINELIST / TRIANGLELIST discards the partial
    //    primitive before it and restarts assembly after it (8.12, 8.13;
    //    measured `E idx16 TRIANGLELIST {0,1,2,FFFF,4,5,6}`), where Metal
    //    keeps index positions and drops the primitive holding the cut;
    //  - a vertex fetched past the end of its buffer reads 0 (8.19.2).
    // Both index rewrites become a host 32-bit index stream. A non-indexed
    // draw's stream counts from 0 with StartVertexLocation as the base
    // vertex, so fetch and SV_VertexID are unchanged.
    const bool ia_direct = !is_capture && !is_geometry_output &&
                           !is_tessellated && !indirect;
    const u32 ia_topology = state.primitive_topology;
    const bool ia_adjacency = ia_topology >= 10 && ia_topology <= 13;
    Buffer* ia_index_buffer = nullptr;
    if (indexed && !indirect) {
        const auto found = m_buffers.find_live(state.index_buffer);
        if (found != nullptr) ia_index_buffer = &(*found);
    }
    const bool ia_wide = state.index_buffer_format == 42;  // R32_UINT
    const u32 ia_cut = ia_wide ? 0xFFFFFFFFu : 0xFFFFu;
    const u32 ia_first_index =
        state.index_buffer_offset / (ia_wide ? 4u : 2u) + start_location;
    e.ia_topology = ia_topology;
    e.ia_index_buffer = ia_index_buffer;
    e.ia_wide = ia_wide;
    e.ia_cut = ia_cut;
    e.ia_first_index = ia_first_index;
    const auto ia_index_at = [&](u32 i) {
        const u8* at = ia_index_buffer->shadow.data() +
                       static_cast<usize>(ia_first_index + i) *
                           (ia_wide ? 4u : 2u);
        u32 value = 0;
        std::memcpy(&value, at, ia_wide ? 4u : 2u);
        return value;
    };
    if (ia_adjacency && indirect && !is_capture &&
        !is_geometry_output && !is_tessellated) {
        // The GPU writes the counts, so the host cannot pick the
        // primitive's own vertices out of the adjacency stream.
        static bool reported = false;
        if (!reported) {
            reported = true;
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d11!Draw*Indirect: "
                         "adjacency topology without a geometry shader\n");
        }
        pipeline_diag("Draw skipped: indirect adjacency draw without a "
                      "geometry shader");
        return false;
    }
    const Buffer::IndexScan* ia_scanned = nullptr;
    bool ia_rewrite = false;
    ::vitreo::graphics::BackendPrimitiveTopology ia_rewritten_topology = call.topology;
    if (ia_direct && (ia_adjacency ||
                      (indexed && (ia_topology == 2 || ia_topology == 4)))) {
        if (indexed) ia_scanned = ia_scan();
        if (scratch.translate_reject != nullptr) return false;
        if (translating && indexed && ia_scanned == nullptr) {
            refuse_translation("an index range it cannot scan");
            return false;
        }
        const bool need = ia_adjacency ||
                          (ia_scanned != nullptr && ia_scanned->has_cut);
        if (need && indexed && ia_scanned == nullptr) {
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr,
                             "[vitreo] UNIMPLEMENTED d3d11!DrawIndexed: "
                             "adjacency or list-cut assembly from a "
                             "GPU-written index buffer\n");
            }
            if (ia_adjacency) {
                pipeline_diag("Draw skipped: adjacency topology without a "
                              "geometry shader needs a CPU-readable index "
                              "buffer");
                return false;
            }
        } else if (need) {
            const auto source = [&](u32 i) {
                return indexed ? ia_index_at(i) : i;
            };
            const u32 vpp = ia_topology == 2 || ia_topology == 10 ? 2u
                          : ia_topology == 4 || ia_topology == 12 ? 3u
                          : ia_topology == 11 ? 2u : 3u;
            ia_rewritten_topology =
                vpp == 2 ? ::vitreo::graphics::BackendPrimitiveTopology::LineList
                         : ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
            ia_rewritten.reserve(count);
            if (ia_topology == 2 || ia_topology == 4 || ia_topology == 10 ||
                ia_topology == 12) {
                // Lists: collect a primitive's vertices; a cut discards the
                // partial one. With adjacency the list is 4 (lines) or 6
                // (triangles) a primitive and its vertices 1,2 or 0,2,4 are
                // the primitive itself.
                const u32 primitive_width = ia_topology == 10 ? 4u
                                          : ia_topology == 12 ? 6u : vpp;
                std::array<u32, 6> held{};
                u32 filled = 0;
                for (u32 i = 0; i < count; ++i) {
                    const u32 value = source(i);
                    if (indexed && value == ia_cut) {
                        filled = 0;
                        continue;
                    }
                    held[filled++] = value;
                    if (filled < primitive_width) continue;
                    filled = 0;
                    if (ia_topology == 10) {
                        ia_rewritten.insert(ia_rewritten.end(),
                                            {held[1], held[2]});
                    } else if (ia_topology == 12) {
                        ia_rewritten.insert(ia_rewritten.end(),
                                            {held[0], held[2], held[4]});
                    } else {
                        ia_rewritten.insert(ia_rewritten.end(), held.begin(),
                                            held.begin() + vpp);
                    }
                }
            } else {
                // Strips with adjacency, cut into segments by the cut value.
                // LINESTRIP_ADJ primitive j is vertices j..j+3 and draws
                // j+1..j+2; TRIANGLESTRIP_ADJ takes its six from the
                // measured table (graphics::triangle_strip_adjacency_vertex)
                // and draws inputs 0, 2 and 4, already in drawing order.
                u32 begin = 0;
                while (begin < count) {
                    u32 end = begin;
                    while (end < count && !(indexed && source(end) == ia_cut)) {
                        ++end;
                    }
                    const u32 length = end - begin;
                    if (ia_topology == 11) {
                        for (u32 j = 0; j + 4 <= length; ++j) {
                            ia_rewritten.insert(
                                ia_rewritten.end(),
                                {source(begin + j + 1), source(begin + j + 2)});
                        }
                    } else {
                        const u32 triangles =
                            ::vitreo::graphics::triangle_strip_adjacency_count(length);
                        for (u32 t = 0; t < triangles; ++t) {
                            for (const u32 k : {0u, 2u, 4u}) {
                                ia_rewritten.push_back(source(
                                    begin +
                                    ::vitreo::graphics::triangle_strip_adjacency_vertex(
                                        t, k, triangles)));
                            }
                        }
                    }
                    begin = end + 1;
                }
            }
            ia_rewrite = true;
        }
    }
    if (ia_rewrite && translating) {
        refuse_translation("a host-assembled index stream");
        return false;
    }
    if (ia_rewrite) {
        if (ia_rewritten.empty()) {
            pipeline_diag("Draw skipped: no complete primitive");
            return false;
        }
        ::vitreo::graphics::BackendBufferDesc stream_desc{};
        stream_desc.byte_width = ia_rewritten.size() * sizeof(u32);
        stream_desc.index_buffer = true;
        ia_index_stream =
            m_backend.create_buffer(stream_desc, ia_rewritten.data());
        if (!ia_index_stream) {
            pipeline_diag("Draw skipped: index stream allocation failed");
            return false;
        }
        call.index_buffer = ia_index_stream.get();
        call.index_32bit = true;
        call.index_buffer_offset = 0;
        call.index_count = static_cast<u32>(ia_rewritten.size());
        call.base_vertex = indexed ? base_vertex
                                   : static_cast<i32>(start_location);
        call.first_vertex = 0;
        call.vertex_count = 0;
        call.topology = ia_rewritten_topology;
    }
    e.ia_scanned = ia_scanned;
    e.ia_rewrite = ia_rewrite;
    return true;
}

/// Zero-padded copies of the vertex streams the draw's range overruns.
/// False when the draw is skipped.
bool D3D11Manager::draw_pad_vertex_streams(DrawEmit& e) {
    DrawExec& d = e.d;
    const GuestAddr context = d.context;
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    const u32 instance_count = d.instance_count;
    const u32 first_instance = d.first_instance;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool indirect = d.indirect;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    const std::vector<::vitreo::graphics::BackendVertexAttribute>* const attributes_in_use = d.attributes_in_use;
    auto& strides = d.strides;
    auto& per_instance = d.per_instance;
    auto& step_rates = d.step_rates;
    auto& constant_slots = d.constant_slots;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const u32 ia_topology = e.ia_topology;
    Buffer* const ia_index_buffer = e.ia_index_buffer;
    const bool ia_wide = e.ia_wide;
    const u32 ia_cut = e.ia_cut;
    const Buffer::IndexScan* const ia_scanned = e.ia_scanned;
    auto& ia_rewritten = e.ia_rewritten;
    const bool ia_rewrite = e.ia_rewrite;
    auto& ia_padded_streams = e.ia_padded_streams;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    const auto ia_scan = [this, &e] { return draw_scan_indices(e); };
    // D3D11.3 8.19.2: a fetch past the end of a vertex buffer returns 0 in
    // the format's components (and the missing-component defaults). Metal
    // reads whatever lies beyond, so a slot the draw's vertex or instance
    // range overruns is served from a zero-padded copy of the bound range
    // (measured: d3d11_a07_ia_probe `A draw POINTLIST n=6 start=61`, `A idx32
    // POINTLIST indices past vb end`). The range is CPU-known for a direct
    // draw; an indexed one takes it from the index buffer's CPU copy.
    if (!is_geometry_output && !is_tessellated && !indirect) {
        std::array<u64, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> attr_end{};
        for (const auto& attr : *attributes_in_use) {
            if (attr.buffer_index >= attr_end.size()) continue;
            attr_end[attr.buffer_index] = std::max<u64>(
                attr_end[attr.buffer_index],
                static_cast<u64>(attr.offset) +
                    d3d11::vertex_format_stride(attr.format));
        }
        // Bytes a slot's fetches reach for element @p last; 0 = none.
        const auto reach = [&](u32 slot, i64 last) -> u64 {
            if (last < 0) return 0;
            const u64 stride_bytes =
                constant_slots[slot] ? 0u : strides[slot];
            return stride_bytes * static_cast<u64>(last) + attr_end[slot];
        };
        // Each slot's buffer is looked up once per draw: the overrun test
        // and the padding pass below both ask.
        std::array<Buffer*, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>
            slot_buffers{};
        u32 slot_buffers_known = 0;
        const auto slot_buffer = [&](u32 slot) -> Buffer* {
            if ((slot_buffers_known & (1u << slot)) == 0) {
                slot_buffers[slot] =
                    m_buffers.find_live(state.vertex_buffers[slot]);
                slot_buffers_known |= 1u << slot;
            }
            return slot_buffers[slot];
        };
        static_assert(::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS <= 32);
        const auto available = [&](u32 slot) -> u64 {
            const Buffer* const guest = slot_buffer(slot);
            if (guest == nullptr) return ~0ull;
            const u64 width = guest->desc.byte_width;
            const u64 offset = call.vertex_buffer_offsets[slot];
            return width > offset ? width - offset : 0u;
        };
        // Largest vertex id the draw fetches; negative = none known. An
        // indexed draw's comes from its index data -- scanned only when the
        // largest index the format can hold would overrun a per-vertex slot.
        i64 max_vertex = -1;
        if (ia_rewrite) {
            max_vertex = static_cast<i64>(*std::max_element(
                             ia_rewritten.begin(), ia_rewritten.end())) +
                         call.base_vertex;
        } else if (!indexed) {
            max_vertex = static_cast<i64>(start_location) + count - 1;
        } else {
            const i64 worst =
                static_cast<i64>(ia_wide ? 0xFFFFFFFEu : 0xFFFEu) + base_vertex;
            bool may_overrun = false;
            for (u32 slot = 0; slot < ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS;
                 ++slot) {
                if (attr_end[slot] == 0 || per_instance[slot] ||
                    constant_slots[slot] ||
                    call.vertex_buffers[slot] == nullptr ||
                    call.vertex_buffers[slot] == scratch.zero_vertex_buffer.get() ||
                    slot >= state.vertex_buffers.size()) {
                    continue;
                }
                may_overrun |= reach(slot, worst) > available(slot);
            }
            if (may_overrun) {
                const auto* overrun_scan =
                    ia_scanned != nullptr ? ia_scanned : ia_scan();
                if (scratch.translate_reject != nullptr) return false;
                if (translating && overrun_scan == nullptr) {
                    refuse_translation("a vertex fetch range it cannot bound");
                    return false;
                }
                if (const auto* scan = overrun_scan) {
                    max_vertex = static_cast<i64>(scan->max_index) + base_vertex;
                } else if (!indirect) {
                    if (gpu_index_diagnostic_requested()) {
                        const auto inspect_indices = [&] {
                            constexpr usize kMaxBytes = 1u << 20;
                            const usize width = ia_wide ? sizeof(u32) : sizeof(u16);
                            const u64 offset = static_cast<u64>(state.index_buffer_offset) +
                                               static_cast<u64>(start_location) * width;
                            const u64 byte_count = static_cast<u64>(count) * width;
                            std::fprintf(stderr,
                                         "[d3d11-gpu-index] pid=%d context=0x%llx "
                                         "ib=0x%llx offset=%llu encoded_offset=%llu count=%u "
                                         "format=%u base=%d topology=%u newer=%d binds=0x%x "
                                         "layout=0x%llx vs=0x%llx ps=0x%llx rt0=0x%llx dsv=0x%llx\n",
                                         static_cast<int>(::getpid()),
                                         static_cast<unsigned long long>(context),
                                         static_cast<unsigned long long>(state.index_buffer),
                                         static_cast<unsigned long long>(offset),
                                         static_cast<unsigned long long>(call.index_buffer_offset),
                                         count, state.index_buffer_format, base_vertex, ia_topology,
                                         ia_index_buffer && ia_index_buffer->gpu_newer,
                                         ia_index_buffer ? ia_index_buffer->desc.bind_flags : 0u,
                                         static_cast<unsigned long long>(state.input_layout),
                                         static_cast<unsigned long long>(state.vertex_shader),
                                         static_cast<unsigned long long>(state.pixel_shader),
                                         static_cast<unsigned long long>(state.render_targets[0]),
                                         static_cast<unsigned long long>(state.depth_stencil_view));
                            if (!ia_index_buffer || !ia_index_buffer->backend ||
                                ia_index_buffer->backend.get() != call.index_buffer ||
                                offset != call.index_buffer_offset ||
                                offset > ia_index_buffer->desc.byte_width ||
                                byte_count > ia_index_buffer->desc.byte_width - offset) {
                                std::fprintf(stderr, "[d3d11-gpu-index] unavailable index slice\n");
                                return;
                            }
                            const usize sample_bytes =
                                static_cast<usize>(std::min<u64>(byte_count, kMaxBytes));
                            if (sample_bytes == 0) return;
                            std::vector<u8> bytes(sample_bytes);
                            if (!m_backend.wait_idle() ||
                                !ia_index_buffer->backend->read(
                                    static_cast<usize>(offset), bytes.data(), bytes.size())) {
                                std::fprintf(stderr, "[d3d11-gpu-index] GPU readback failed\n");
                                return;
                            }
                            u32 lowest = std::numeric_limits<u32>::max(), highest = 0, cuts = 0;
                            for (usize pos = 0; pos < bytes.size(); pos += width) {
                                u32 index = 0;
                                std::memcpy(&index, bytes.data() + pos, width);
                                if (index == ia_cut) {
                                    ++cuts;
                                    continue;
                                }
                                lowest = std::min(lowest, index);
                                highest = std::max(highest, index);
                            }
                            const usize sampled = sample_bytes / width;
                            const bool has_vertices = cuts < sampled;
                            const i64 min_vertex = has_vertices ? static_cast<i64>(lowest) + base_vertex : 0;
                            const i64 last_vertex = has_vertices ? static_cast<i64>(highest) + base_vertex : 0;
                            std::fprintf(stderr,
                                         "[d3d11-gpu-index] sampled=%zu/%u cuts=%u "
                                         "min_index=%u max_index=%u min_vertex=%lld max_vertex=%lld\n",
                                         sampled, count, cuts, has_vertices ? lowest : 0u, highest,
                                         static_cast<long long>(min_vertex),
                                         static_cast<long long>(last_vertex));
                            for (u32 slot = 0; slot < attr_end.size() &&
                                               slot < state.vertex_buffers.size(); ++slot) {
                                if (attr_end[slot] == 0 || per_instance[slot] || constant_slots[slot] ||
                                    !call.vertex_buffers[slot] ||
                                    call.vertex_buffers[slot] == scratch.zero_vertex_buffer.get()) continue;
                                const u64 needed = has_vertices ? reach(slot, last_vertex) : 0;
                                const u64 bound = available(slot);
                                std::fprintf(stderr,
                                             "[d3d11-gpu-index] slot=%u vb=0x%llx stride=%u "
                                             "needed=%llu available=%llu sampled_oob=%d\n",
                                             slot, static_cast<unsigned long long>(state.vertex_buffers[slot]),
                                             strides[slot], static_cast<unsigned long long>(needed),
                                             static_cast<unsigned long long>(bound),
                                             has_vertices && (min_vertex < 0 || needed > bound));
                            }
                        };
                        inspect_indices();
                    }
                    static bool reported = false;
                    if (!reported) {
                        reported = true;
                        std::fprintf(stderr,
                                     "[vitreo] UNIMPLEMENTED d3d11!DrawIndexed: "
                                     "out-of-bounds vertex fetch through a "
                                     "GPU-written index buffer is not "
                                     "zeroed\n");
                    }
                }
            }
        }
        for (u32 slot = 0; slot < ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS;
             ++slot) {
            if (attr_end[slot] == 0 || call.vertex_buffers[slot] == nullptr ||
                call.vertex_buffers[slot] == scratch.zero_vertex_buffer.get() ||
                slot >= state.vertex_buffers.size()) {
                continue;
            }
            Buffer* const guest = slot_buffer(slot);
            if (guest == nullptr) continue;
            i64 last = -1;
            if (constant_slots[slot]) {
                last = 0;
            } else if (per_instance[slot]) {
                const u32 instances = std::max(1u, instance_count);
                last = static_cast<i64>(first_instance) +
                       (step_rates[slot] == 0
                            ? 0
                            : (instances - 1) / step_rates[slot]);
            } else {
                last = max_vertex;
            }
            if (last < 0) continue;
            const u64 needed = reach(slot, last);
            const u64 offset = call.vertex_buffer_offsets[slot];
            const u64 bound = available(slot);
            if (needed <= bound) continue;
            if (translating) {
                refuse_translation("a zero-padded vertex stream");
                return false;
            }
            constexpr u64 kMaxPaddedStream = 256ull << 20;
            if (needed > kMaxPaddedStream) {
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED d3d11!Draw: "
                                 "out-of-bounds vertex fetch more than 256 MB "
                                 "past a buffer's end is not zeroed\n");
                }
                continue;
            }
            ::vitreo::graphics::BackendBufferDesc padded_desc{};
            padded_desc.byte_width = static_cast<usize>((needed + 15u) & ~15ull);
            padded_desc.vertex_buffer = true;
            const std::vector<u8> zeros(padded_desc.byte_width, 0);
            auto padded = m_backend.create_buffer(padded_desc, zeros.data());
            if (!padded) continue;
            if (bound != 0 &&
                !m_backend.copy_buffer_region(padded.get(), 0,
                                              call.vertex_buffers[slot], offset,
                                              bound)) {
                continue;
            }
            note_gpu_use((*guest));
            call.vertex_buffers[slot] = padded.get();
            call.vertex_buffer_offsets[slot] = 0;
            if (slot == 0) {
                call.vertex_buffer = padded.get();
                call.vertex_buffer_offset = 0;
            }
            ia_padded_streams.push_back(std::move(padded));
        }
    }
    return true;
}

/// The vertex-pull table, each stage's descriptor tables and the flat
/// constant buffers. False when the draw is skipped.
bool D3D11Manager::draw_stage_buffers(DrawEmit& e) {
    DrawExec& d = e.d;
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool is_geometry_output = d.is_geometry_output;
    const u32 ps_twins = d.ps_twins;
    const u32 vs_twins = d.vs_twins;
    const InputLayout* const input_layout = d.input_layout;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    auto& ia_padded_streams = e.ia_padded_streams;
    auto& vs_layout = e.vs_layout;
    auto& ps_layout = e.ps_layout;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    // Vertex pulling (InputLayout::vertex_pulling): the table of every
    // slot's {device address, stride, bytes from the bound offset}; an
    // unbound slot is all zero and reads 0 (D3D11.3 8.19.2). The slots'
    // buffers are only made resident for the shader's own fetches.
    if (input_layout != nullptr && input_layout->vertex_pulling &&
        !is_geometry_output && translating) {
        refuse_translation("vertex pulling");
        return false;
    }
    if (input_layout != nullptr && input_layout->vertex_pulling &&
        !is_geometry_output) {
        std::array<u32, ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRIES *
                            ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS>
            table{};
        // A capture of one instance at a time keeps the draw's first
        // instance and biases SV_InstanceID; per-instance data steps by the
        // same bias (VERTEX_PULL_TABLE_HEADER).
        if (is_capture && variant != nullptr) {
            table[::vitreo::graphics::VERTEX_PULL_TABLE_HEADER *
                      ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS +
                  2] = variant->instance_id_bias;
        }
        call.vertex_buffers.fill(nullptr);
        call.vertex_buffer_offsets.fill(0);
        call.vertex_buffer = nullptr;
        call.vertex_buffer_offset = 0;
        for (u32 slot = 0; slot < ::vitreo::graphics::VERTEX_PULL_TABLE_SLOTS &&
                           slot < state.vertex_buffers.size();
             ++slot) {
            if (state.vertex_buffers[slot] == 0) continue;
            const auto guest = m_buffers.find_live(state.vertex_buffers[slot]);
            if (guest == nullptr || !guest->backend) continue;
            const u64 width = guest->desc.byte_width;
            const u64 offset = state.vertex_buffer_offsets[slot];
            const u64 address = guest->backend->device_address();
            if (address == 0 || offset >= width) continue;
            note_gpu_use((*guest));
            u32* entry = &table[slot * ::vitreo::graphics::VERTEX_PULL_TABLE_ENTRY_WORDS];
            entry[0] = static_cast<u32>(address + offset);
            entry[1] = static_cast<u32>((address + offset) >> 32);
            entry[2] = state.vertex_buffer_strides[slot];
            entry[3] = static_cast<u32>(std::min<u64>(width - offset,
                                                      0xFFFFFFFFull));
            call.vertex_buffers[slot] = guest->backend.get();
        }
        ::vitreo::graphics::BackendBufferDesc table_desc{};
        table_desc.byte_width = sizeof(table);
        table_desc.shader_resource = true;
        auto table_buffer = m_backend.create_buffer(table_desc, table.data());
        if (!table_buffer) {
            pipeline_diag("Draw skipped: vertex-pull table allocation failed");
            return false;
        }
        call.vertex_pull_table = table_buffer.get();
        call.vertex_pull_table_offset = 0;
        ia_padded_streams.push_back(std::move(table_buffer));
    }

    // Which binding mode each stage is in was decided when its shader was
    // compiled, from the registers the shader declares. The two modes want the
    // same Metal buffer indices, so a stage is in exactly one of them -- but the
    // stages are independent, and a flat VS paired with a table-reading PS is
    // both legal and normal, because Metal's index namespace is per stage.
    if (const auto vs = m_vertex_shaders.find_live(state.vertex_shader);
        vs != nullptr) {
        vs_layout = vs->binding_layout;
    }
    if (const auto ps = m_pixel_shaders.find_live(state.pixel_shader);
        ps != nullptr) {
        ps_layout = ps->binding_layout;
    }
    if (!sync_descriptor_tables(state, d3d11::StageBindings::Vertex, vs_layout,
                                call.vertex_descriptor_tables, vs_twins)) {
        pipeline_diag("Draw skipped: vertex descriptor tables unavailable");
        return false;
    }
    if (!sync_descriptor_tables(state, d3d11::StageBindings::Pixel, ps_layout,
                                call.fragment_descriptor_tables, ps_twins)) {
        pipeline_diag("Draw skipped: pixel descriptor tables unavailable");
        return false;
    }

    for (u32 i = 0; i < ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS; ++i) {
        if (!vs_layout.uses_descriptor_tables &&
            state.vertex_constant_buffers[i] != 0) {
            auto buf = m_buffers.find_live(state.vertex_constant_buffers[i]);
            if (buf != nullptr) {
                call.vertex_constant_buffers[i] = buf->backend.get();
                // Learn: *SetConstantBuffers1 measures the window in constants
                // of 16 bytes. Zero is the whole buffer, which is what the
                // D3D11.0 entry point always binds.
                call.vertex_constant_buffer_offsets[i] =
                    constant_buffer_byte_offset(buf->desc.byte_width,
                                                state.vertex_constant_first[i]);
            }
        }
        if (!ps_layout.uses_descriptor_tables &&
            state.pixel_constant_buffers[i] != 0) {
            auto buf = m_buffers.find_live(state.pixel_constant_buffers[i]);
            if (buf != nullptr) {
                call.fragment_constant_buffers[i] = buf->backend.get();
                call.fragment_constant_buffer_offsets[i] =
                    constant_buffer_byte_offset(buf->desc.byte_width,
                                                state.pixel_constant_first[i]);
            }
        }
    }
    return true;
}

/// The flat t# / s# / u# bindings, the push blocks and the viewport.
/// False when the draw is skipped.
bool D3D11Manager::draw_stage_resources(DrawEmit& e) {
    DrawExec& d = e.d;
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    const bool is_capture = d.is_capture;
    const bool is_geometry_output = d.is_geometry_output;
    VertexShader* const vs = d.vs;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    const u32 ps_twins = d.ps_twins;
    const u32 vs_twins = d.vs_twins;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const bool native_states = e.native_states;
    ::vitreo::graphics::BackendNativeStates& native = e.native;
    auto& fragment_push = e.fragment_push;
    auto& vertex_push = e.vertex_push;
    auto& vs_layout = e.vs_layout;
    auto& ps_layout = e.ps_layout;
    const auto bind_shader_resource =
        [this](GuestAddr srv_address,
               const ::vitreo::graphics::BackendTexture2D*& texture_2d,
               ::vitreo::graphics::BackendTextureViewDesc& backend_view,
               const ::vitreo::graphics::BackendTexture3D*& texture_3d) {
        resolve_shader_resource(srv_address, texture_2d, backend_view,
                                texture_3d);
    };
    const auto bind_buffer_resource =
        [this](GuestAddr srv_address, const ::vitreo::graphics::BackendBuffer*& out_buffer,
               u64& out_offset,
               const ::vitreo::graphics::BackendTextureBuffer*& out_texture_buffer) {
        resolve_buffer_resource(srv_address, out_buffer, out_offset,
                                out_texture_buffer);
    };
    // Both SRV resolvers leave their outputs untouched for an empty slot, so
    // an empty slot skips them; the sampler resolves regardless (a null
    // sampler slot still binds the default sampler).
    // ---- sampler-memo: each stage's s# as resolve_sampler leaves them,
    // keyed by the sampler array's stamp.
    const bool sampler_memo =
        scratch.memo_on(d3d11::draw_memo::Part::SamplerMemo);
    // srv-memo: each stage's flat t# keyed by the SRV array's stamp.
    const bool srv_memo =
        scratch.memo_on(d3d11::draw_memo::Part::SrvMemo);
    if (srv_memo) {
        const auto apply = [](const ResolvedSrvs& r, auto& textures,
                              auto& views, auto& textures_3d, auto& buffers,
                              auto& offsets, auto& texture_buffers) {
            for (u32 i = 0; i < ResolvedSrvs::N; ++i) {
                textures[i] = r.textures[i];
                views[i] = r.views[i];
                textures_3d[i] = r.textures_3d[i];
                buffers[i] = r.buffers[i];
                offsets[i] = r.offsets[i];
                texture_buffers[i] = r.texture_buffers[i];
            }
        };
        if (!ps_layout.uses_descriptor_tables) {
            apply(resolved_srvs(scratch, 0, state.pixel_shader_resources),
                  call.textures, call.texture_views, call.textures_3d,
                  call.fragment_srv_buffers, call.fragment_srv_buffer_offsets,
                  call.fragment_srv_texture_buffers);
        }
        if (!vs_layout.uses_descriptor_tables) {
            apply(resolved_srvs(scratch, 1, state.vertex_shader_resources),
                  call.vertex_textures, call.vertex_texture_views,
                  call.vertex_textures_3d, call.vertex_srv_buffers,
                  call.vertex_srv_buffer_offsets,
                  call.vertex_srv_texture_buffers);
        }
    }
    if (sampler_memo) {
        if (!ps_layout.uses_descriptor_tables) {
            const ResolvedSamplers& r =
                resolved_samplers(scratch, 0, state.pixel_samplers, native_states);
            std::copy(r.descs.begin(), r.descs.end(), call.samplers.begin());
            if (native_states) native.samplers = r.natives;
        }
        if (!vs_layout.uses_descriptor_tables) {
            const ResolvedSamplers& r =
                resolved_samplers(scratch, 1, state.vertex_samplers, native_states);
            std::copy(r.descs.begin(), r.descs.end(),
                      call.vertex_samplers.begin());
            if (native_states) native.vertex_samplers = r.natives;
        }
    }
    // ---- end of the memo
    for (u32 i = 0; i < ::vitreo::graphics::BACKEND_MAX_TEXTURE_SLOTS; ++i) {
        if (!ps_layout.uses_descriptor_tables) {
            if (!srv_memo && state.pixel_shader_resources[i] != 0) {
                bind_shader_resource(
                    state.pixel_shader_resources[i], call.textures[i],
                    call.texture_views[i], call.textures_3d[i]);
                bind_buffer_resource(state.pixel_shader_resources[i],
                                     call.fragment_srv_buffers[i],
                                     call.fragment_srv_buffer_offsets[i],
                                     call.fragment_srv_texture_buffers[i]);
            }
            if (!sampler_memo) {
                (void)resolve_sampler(state.pixel_samplers[i],
                                      call.samplers[i], nullptr,
                                      native_states ? &native.samplers[i]
                                                    : nullptr);  // native-state
            }
        }
        if (!vs_layout.uses_descriptor_tables) {
            if (!srv_memo && state.vertex_shader_resources[i] != 0) {
                bind_shader_resource(
                    state.vertex_shader_resources[i], call.vertex_textures[i],
                    call.vertex_texture_views[i], call.vertex_textures_3d[i]);
                bind_buffer_resource(state.vertex_shader_resources[i],
                                     call.vertex_srv_buffers[i],
                                     call.vertex_srv_buffer_offsets[i],
                                     call.vertex_srv_texture_buffers[i]);
            }
            if (!sampler_memo) {
                (void)resolve_sampler(state.vertex_samplers[i],
                                      call.vertex_samplers[i], nullptr,
                                      native_states
                                          ? &native.vertex_samplers[i]
                                          : nullptr);  // native-state
            }
        }
    }
    for (u32 i = 0; i < ::vitreo::graphics::BACKEND_MAX_TEXTURE_SLOTS; ++i) {
        if (!ps_layout.uses_descriptor_tables && call.textures[i] != nullptr &&
            !d3d11::fit_view_to_declaration(ps_layout, false, i,
                                            call.texture_views[i])) {
            call.textures[i] = nullptr;
        }
        if (!vs_layout.uses_descriptor_tables &&
            call.vertex_textures[i] != nullptr &&
            !d3d11::fit_view_to_declaration(vs_layout, false, i,
                                            call.vertex_texture_views[i])) {
            call.vertex_textures[i] = nullptr;
        }
    }
    // Fragment-stage u# registers. Learn
    // (OMSetRenderTargetsAndUnorderedAccessViews): for the graphics pipeline the
    // UAVs share the u# space with the render targets, and UAVStartSlot is the
    // absolute index -- which is how the context stored them, so slot N here is
    // register uN.
    //
    // Unlike b#/t#/s# these stay on the flat path in both binding modes. D3D11.0
    // caps u# at 8 (D3D11_PS_CS_UAV_REGISTER_COUNT), which the flat windows
    // already reach, so a table would buy nothing; and set 3 is deliberately
    // left discrete for a pixel shader so the two coexist.
    for (u32 slot = 0; slot < ::vitreo::graphics::BACKEND_MAX_TEXTURE_SLOTS &&
                       slot < state.output_merger_unordered_access_views.size();
         ++slot) {
        if (ps_layout.legacy_atomic_uav(slot)) {
            const auto binding = legacy_atomic_uav_binding(
                state.output_merger_unordered_access_views[slot], ps_layout, slot);
            call.fragment_uav_buffers[slot] = binding.buffer;
            call.fragment_uav_buffer_offsets[slot] = binding.offset;
            continue;
        }
        const auto view = m_unordered_access_views.find_live(
            state.output_merger_unordered_access_views[slot]);
        if (view == nullptr) continue;
        if (view->texture_buffer != nullptr) {
            // RWBuffer<T>: the pixel shader declares a read_write
            // texture_buffer at BACKEND_UAV_TEXTURE_BASE + slot.
            call.fragment_uav_texture_buffers[slot] =
                view->texture_buffer.get();
            continue;
        }
        if (view->buffer != 0) {
            const auto buffer = m_buffers.find_live(view->buffer);
            if (buffer != nullptr && buffer->backend) {
                call.fragment_uav_buffers[slot] = buffer->backend.get();
                call.fragment_uav_buffer_offsets[slot] =
                    view->first_element * view->element_bytes;
            }
            continue;
        }
        const auto texture = m_textures.find_live(view->texture);
        if (texture == nullptr) continue;
        if (texture->volume) {
            // One mip under the view's format (volume_uav_binding).
            // A translating deferred context writes none of the texture's
            // DIAGNOSTIC fields: they are the immediate context's.
            ::vitreo::graphics::BackendTexture3D* volume =
                volume_uav_binding((*view), (*texture), slot, !translating);
            if (volume == nullptr) continue;
            if (!translating) {
                ++texture->diag_uav_binds;
                texture->diag_uav_writer = state.pixel_shader;
                texture->diag_uav_writer_compute = false;
            }
            call.fragment_uav_textures_3d[slot] = volume;
            continue;
        }
        ::vitreo::graphics::BackendTextureViewDesc uav_view = uav_texture_view(
            view->view_dimension, view->mip_slice,
            view->first_array_slice, view->array_size,
            backend_format(view->format),
            texture->backend->desc().pixel_format);
        if (!d3d11::fit_view_to_declaration(ps_layout, true, slot, uav_view)) {
            continue;
        }
        if (!translating) {
            ++texture->diag_uav_binds;
            texture->diag_uav_writer = state.pixel_shader;
            texture->diag_uav_writer_compute = false;
        }
        call.fragment_uav_textures[slot] = texture->backend.get();
        call.fragment_uav_texture_views[slot] = uav_view;
    }
    // A capture draw runs no pixel shader, so it moves no counter.
    if (!is_capture &&
        !bind_uav_counters(state.output_merger_unordered_access_views,
                           ps_layout, call.fragment_uav_counters)) {
        pipeline_diag("Draw skipped: a UAV counter is unbound");
        return false;
    }

    call.fragment_constants = &fragment_push;
    call.fragment_constants_size = sizeof(fragment_push);
    // The flat model binds s0..s7's twins at Metal samplers 8..15; a
    // descriptor-table shader finds its twins in its sampler table.
    call.fragment_border_twin_mask =
        pixel_shader_disabled || ps->binding_layout.uses_descriptor_tables
            ? 0u : (ps_twins & 0xFFu);
    // Every draw: a guarded vertex shader reads its t# view sizes from this
    // block whether or not it samples through border twins. Leaving it
    // unbound handed GPU-scene loads whatever buffer(0) last held.
    call.vertex_constants = &vertex_push;
    call.vertex_constants_size = sizeof(vertex_push);
    call.vertex_border_twin_mask =
        vs->binding_layout.uses_descriptor_tables ? 0u
                                                         : (vs_twins & 0xFFu);

    call.viewport = state.viewports[0];
    call.scissor_enabled = false;
    // D3D11's implicit rasterizer state is solid fill with clockwise fronts
    // and back-face culling when no object is bound.
    call.cull_mode = ::vitreo::graphics::BackendCullMode::Back;
    const auto& scissor = state.scissor_rects[0];
    call.scissor = {scissor[0], scissor[1], scissor[2], scissor[3]};
    if (!is_capture && (is_geometry_output ? variant->viewport_array
                                           : vs->writes_viewport_index)) {
        // The shader picks the viewport; indices past the bound count are
        // disabled (Learn RSSetViewports), which the backend enforces. The
        // scissor array is read only when scissoring is on, and D3D pairs
        // rect i with viewport i.
        call.viewports = state.viewports.data();
        call.scissors = state.scissor_rects.data();
        call.viewport_count = state.viewport_count;
    }
    e.sampler_memo = sampler_memo;
    return true;
}

/// VITREO_D3D11_DUMP_DRAW: the draw's buffers and shader bytecode.
void D3D11Manager::draw_dump_buffers(DrawExec& d, const char* draw_dump_prefix,
                                     const int draw_number,
                                     const bool metadata_only,
                                     char (&path)[768]) {
    const bool indexed = d.indexed;
    ContextState& state = d.state;
    const auto dump_buffer = [&](const char* kind, unsigned slot,
                                 GuestAddr address) {
        if (address == 0) return;
        auto buffer = m_buffers.find_live(address);
        if (buffer == nullptr) return;
        std::snprintf(path, sizeof(path), "%s-draw%d-%s%u.bin",
                      draw_dump_prefix, draw_number, kind, slot);
        if (FILE* file = std::fopen(path, "wb")) {
            std::fwrite(buffer->shadow.data(), 1,
                        buffer->shadow.size(), file);
            std::fclose(file);
        }
    };
    if (!metadata_only) {
        for (unsigned slot = 0; slot < state.vertex_buffers.size();
             ++slot) {
            dump_buffer("vb", slot, state.vertex_buffers[slot]);
        }
        for (unsigned slot = 0;
             slot < state.vertex_constant_buffers.size(); ++slot) {
            dump_buffer("vcb", slot,
                        state.vertex_constant_buffers[slot]);
        }
        for (unsigned slot = 0;
             slot < state.pixel_constant_buffers.size(); ++slot) {
            dump_buffer("pcb", slot,
                        state.pixel_constant_buffers[slot]);
        }
        if (indexed) dump_buffer("ib", 0, state.index_buffer);
    }

    // The shaders themselves, so a captured draw can be replayed or
    // disassembled without a second run: vs/ps DXBC by draw number.
    const auto dump_bytecode = [&](const char* kind,
                                   const std::vector<u8>& bytes) {
        if (bytes.empty()) return;
        std::snprintf(path, sizeof(path), "%s-draw%d-%s.dxbc",
                      draw_dump_prefix, draw_number, kind);
        if (FILE* file = std::fopen(path, "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), file);
            std::fclose(file);
        }
    };
    if (const auto dvs = m_vertex_shaders.find_live(state.vertex_shader);
        dvs != nullptr) {
        dump_bytecode("vs", dvs->bytecode);
    }
    if (const auto dps = m_pixel_shaders.find_live(state.pixel_shader);
        dps != nullptr) {
        dump_bytecode("ps", dps->bytecode);
    }
}

/// VITREO_D3D11_DUMP_DRAW: the draw's description (and, opted in, its
/// sampled textures and vertex-stage buffers read back).
void D3D11Manager::draw_dump_description(DrawExec& d,
                                         const char* draw_dump_prefix,
                                         const int draw_number,
                                         const bool metadata_only,
                                         char (&path)[768]) {
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    const u32 instance_count = d.instance_count;
    const u32 first_instance = d.first_instance;
    const GuestAddr indirect_args = d.indirect_args;
    const u32 indirect_offset = d.indirect_offset;
    ContextState& state = d.state;
    std::snprintf(path, sizeof(path), "%s-draw%d.txt",
                  draw_dump_prefix, draw_number);
    if (FILE* file = std::fopen(path, "wb")) {
        std::fprintf(file,
                     "indexed=%u count=%u start=%u base=%d "
                     "instances=%u first_instance=%u "
                     "topology=%u\n",
                     indexed ? 1u : 0u, count, start_location,
                     base_vertex, instance_count, first_instance,
                     state.primitive_topology);
        // Indirect draws: the counts above are the CPU-side zeros; the
        // real ones are in the args buffer, written by GPU culling.
        // VITREO_D3D11_DUMP_DRAW_INDIRECT=1 reads them back (waits).
        if (indirect_args != 0) {
            std::fprintf(file, "indirect_args=0x%llx offset=%u",
                         static_cast<unsigned long long>(indirect_args),
                         indirect_offset);
            const auto args = m_buffers.find_live(indirect_args);
            if (switches::d3d11::d3d11_dump_draw_indirect.read_now() &&
                args != nullptr && args->backend) {
                std::array<u32, 5> words{};
                m_backend.wait_idle();
                if (args->backend->read(
                        indirect_offset, words.data(),
                        (indexed ? 5u : 4u) * sizeof(u32))) {
                    std::fprintf(file, " gpu_args=%u,%u,%u,%u,%u",
                                 words[0], words[1], words[2],
                                 words[3], words[4]);
                }
            }
            std::fprintf(file, "\n");
        }
        const auto dump_dsv = m_depth_stencil_views.find_live(state.depth_stencil_view);
        const auto dump_rtv = m_render_target_views.find_live(state.render_targets[0]);
        std::fprintf(
            file,
            "vs=0x%llx ps=0x%llx layout=0x%llx rt0=0x%llx "
            "dsv=0x%llx rt0_tex=0x%llx dsv_tex=0x%llx dsv_flags=%u "
            "dsv_mip=%u\n",
            static_cast<unsigned long long>(state.vertex_shader),
            static_cast<unsigned long long>(state.pixel_shader),
            static_cast<unsigned long long>(state.input_layout),
            static_cast<unsigned long long>(state.render_targets[0]),
            static_cast<unsigned long long>(state.depth_stencil_view),
            static_cast<unsigned long long>(
                dump_rtv != nullptr
                    ? dump_rtv->texture : 0),
            static_cast<unsigned long long>(
                dump_dsv != nullptr
                    ? dump_dsv->texture : 0),
            dump_dsv != nullptr
                ? dump_dsv->flags : 0u,
            dump_dsv != nullptr
                ? dump_dsv->mip_slice : 0u);
        const auto depth_state = m_depth_stencil_states.find_live(state.depth_stencil_state);
        if (depth_state != nullptr) {
            const auto& depth = depth_state->desc;
            std::fprintf(file,
                "depth_enable=%u depth_write=%u depth_func=%u "
                "stencil_enable=%u stencil_ref=%u "
                "stencil_read=%u stencil_write=%u "
                "front=%u,%u,%u,%u back=%u,%u,%u,%u\n",
                depth.depth_enable, depth.depth_write_mask,
                depth.depth_func, depth.stencil_enable,
                state.stencil_ref, depth.stencil_read_mask,
                depth.stencil_write_mask,
                depth.front_stencil_fail_op,
                depth.front_stencil_depth_fail_op,
                depth.front_stencil_pass_op, depth.front_stencil_func,
                depth.back_stencil_fail_op,
                depth.back_stencil_depth_fail_op,
                depth.back_stencil_pass_op, depth.back_stencil_func);
        }
        for (u32 slot = 0; slot < state.viewport_count; ++slot) {
            const auto& vp = state.viewports[slot];
            std::fprintf(file, "viewport %u %.9g %.9g %.9g %.9g %.9g %.9g\n",
                         slot, vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]);
        }
        const auto raster = m_rasterizer_states.find_live(state.rasterizer_state);
        std::fprintf(file, "scissor_enabled %u\n",
                     raster != nullptr && raster->desc.scissor_enable != 0 ? 1u : 0u);
        for (u32 slot = 0; slot < state.scissor_rect_count; ++slot) {
            const auto& rect = state.scissor_rects[slot];
            std::fprintf(file, "scissor %u %d %d %d %d\n",
                         slot, rect[0], rect[1], rect[2], rect[3]);
        }
        for (u32 slot = 0; slot < d.color_targets.size(); ++slot) {
            const auto* target = d.color_targets[slot];
            if (target == nullptr) continue;
            const auto& desc = target->desc();
            const u32 mip = d.color_mip_slices[slot];
            std::fprintf(file, "target %u %u %u %u %u %u %u %u %u\n", slot,
                         d.color_view_formats[slot], mip, d.color_array_slices[slot],
                         d.color_array_sizes[slot],
                         std::max(1u, desc.width >> std::min(mip, 31u)),
                         std::max(1u, desc.height >> std::min(mip, 31u)),
                         d.blend_enables[slot] ? 1u : 0u, d.write_masks[slot]);
        }
        const auto dump_layout = m_input_layouts.find_live(state.input_layout);
        if (dump_layout != nullptr) {
            for (const auto& element : dump_layout->elements) {
                std::fprintf(
                    file,
                    "input=%s%u format=%u slot=%u offset=%u "
                    "class=%u step=%u\n",
                    element.semantic_name.c_str(),
                    element.semantic_index, element.format,
                    element.input_slot, element.aligned_byte_offset,
                    element.input_slot_class,
                    element.instance_data_step_rate);
            }
        }
        for (unsigned slot = 0; slot < state.vertex_buffers.size();
             ++slot) {
            std::fprintf(file,
                         "vb%u=0x%llx stride=%u offset=%u\n", slot,
                         static_cast<unsigned long long>(
                             state.vertex_buffers[slot]),
                         state.vertex_buffer_strides[slot],
                         state.vertex_buffer_offsets[slot]);
        }
        std::fprintf(file,
                     "ib=0x%llx format=%u offset=%u\n",
                     static_cast<unsigned long long>(
                         state.index_buffer),
                     state.index_buffer_format,
                     state.index_buffer_offset);
        for (unsigned slot = 0;
             slot < state.vertex_constant_buffers.size(); ++slot) {
            std::fprintf(
                file, "vcb%u=0x%llx pcb%u=0x%llx\n", slot,
                static_cast<unsigned long long>(
                    state.vertex_constant_buffers[slot]),
                slot,
                static_cast<unsigned long long>(
                    state.pixel_constant_buffers[slot]));
            if (state.vertex_constant_buffers[slot] != 0) {
                std::fprintf(file, "cbwindow vs %u %u %u\n", slot,
                             state.vertex_constant_first[slot],
                             state.vertex_constant_count[slot]);
            }
            if (state.pixel_constant_buffers[slot] != 0) {
                std::fprintf(file, "cbwindow ps %u %u %u\n", slot,
                             state.pixel_constant_first[slot],
                             state.pixel_constant_count[slot]);
            }
        }
        const auto dump_samplers = [&](const char* stage, const auto& samplers) {
            for (u32 slot = 0; slot < samplers.size(); ++slot) {
                const auto sampler = m_sampler_states.find_live(samplers[slot]);
                if (sampler == nullptr) continue;
                const auto& s = sampler->desc;
                std::fprintf(file, "sampler %s %u %u %u %u %u %.9g %u %u "
                                   "%.9g %.9g %.9g %.9g %.9g %.9g\n",
                             stage, slot, s.filter, s.address_u, s.address_v, s.address_w,
                             s.mip_lod_bias, s.max_anisotropy, s.comparison_func,
                             s.border_color[0], s.border_color[1], s.border_color[2],
                             s.border_color[3], s.min_lod, s.max_lod);
            }
        };
        dump_samplers("vs", state.vertex_samplers);
        dump_samplers("ps", state.pixel_samplers);
        const bool dump_textures = !metadata_only &&
            switches::d3d11::d3d11_dump_draw_textures.read_now();
        // Cap the additional raw output across all SRVs of one draw. Admit a
        // complete mip window before allocating or starting GPU readback.
        usize raw_bytes_left = 128 * 1024 * 1024;
        bool tried_texture_wait = false;
        bool textures_ready = false;
        const auto wait_for_textures = [&] {
            if (!tried_texture_wait) {
                tried_texture_wait = true;
                textures_ready = m_backend.wait_idle();
            }
            return textures_ready;
        };
        const auto write_texture = [](const char* texture_path,
                                      const std::vector<u8>& bytes) {
            FILE* texture_file = std::fopen(texture_path, "wb");
            if (texture_file == nullptr) return false;
            const bool written =
                std::fwrite(bytes.data(), 1, bytes.size(), texture_file) == bytes.size();
            const bool closed = std::fclose(texture_file) == 0;
            if (!written || !closed) ::unlink(texture_path);
            return written && closed;
        };
        for (unsigned slot = 0;
             slot < state.pixel_shader_resources.size(); ++slot) {
            const GuestAddr srv_address =
                state.pixel_shader_resources[slot];
            GuestAddr texture_address = 0;
            u32 format = 0;
            u32 most_detailed_mip = 0;
            u32 mip_levels = 0;
            const auto srv = m_shader_resource_views.find_live(srv_address);
            if (srv != nullptr) {
                texture_address = srv->texture;
                format = srv->format;
                most_detailed_mip = srv->most_detailed_mip;
                mip_levels = srv->mip_levels;
            }
            const auto texture = dump_textures ? m_textures.find_live(texture_address)
                                               : nullptr;
            if (texture != nullptr && texture->backend) {
                using namespace ::vitreo::graphics;
                const auto& desc = texture->desc;
                const u32 first_width =
                    std::max(1u, desc.width >> std::min(most_detailed_mip, 31u));
                const u32 first_height =
                    std::max(1u, desc.height >> std::min(most_detailed_mip, 31u));
                const bool legacy_rgba = (format == 28 || format == 87) &&
                    first_width <= 2048 && first_height <= 2048;
                bool legacy_read = false;
                const auto dump_legacy = [&](const std::vector<u8>& pixels) {
                    char texture_path[768];
                    const int n = std::snprintf(texture_path, sizeof(texture_path),
                        "%s-draw%d-t%u-%ux%u.rgba", draw_dump_prefix, draw_number,
                        slot, first_width, first_height);
                    if (n > 0 && static_cast<usize>(n) < sizeof(texture_path)) {
                        (void)write_texture(texture_path, pixels);
                    }
                };
                const auto& backing = texture->backend->desc();
                const auto storage = backing.pixel_format;
                const auto view = pixel_format_from_dxgi(format);
                const auto info = format_table(storage);
                const auto view_info = format_table(view);
                const bool plain = srv->view_dimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
                    !texture->linear && !texture->volume && desc.array_size == 1 &&
                    desc.sample_count == 1 && srv->first_array_slice == 0 &&
                    srv->array_size == 1;
                const bool native_layout = !backing.depth_stencil && !backing.cube &&
                    !dxgi_format_has_video_views(desc.format) &&
                    backing.width == desc.width && backing.height == desc.height &&
                    storage == pixel_format_from_dxgi(desc.format) &&
                    dxgi_copy_formats_compatible(desc.format, format) &&
                    info.mtl_pixel_format != 0 && view_info.mtl_pixel_format != 0 &&
                    !info.is_depth && !view_info.is_depth &&
                    info.is_compressed == view_info.is_compressed &&
                    info.bytes_per_pixel == view_info.bytes_per_pixel &&
                    compressed_block_bytes(storage) == compressed_block_bytes(view);
                if (plain && native_layout && mip_levels != 0 &&
                    most_detailed_mip < backing.mip_levels &&
                    mip_levels <= backing.mip_levels - most_detailed_mip) {
                    struct Mip {
                        u32 width, height, pitch, rows;
                        usize bytes;
                    };
                    std::vector<Mip> mips;
                    usize total = 0;
                    const usize unit_bytes = info.is_compressed
                        ? compressed_block_bytes(storage) : info.bytes_per_pixel;
                    for (u32 i = 0; i < mip_levels; ++i) {
                        const u32 mip = std::min(most_detailed_mip + i, 31u);
                        const u32 width = std::max(1u, desc.width >> mip);
                        const u32 height = std::max(1u, desc.height >> mip);
                        const usize pitch = block_columns(storage, width) * unit_bytes;
                        const u32 rows = block_rows(storage, height);
                        if (pitch == 0 || pitch > (raw_bytes_left - total) / rows) break;
                        const usize bytes = pitch * rows;
                        total += bytes;
                        mips.push_back({width, height, static_cast<u32>(pitch), rows, bytes});
                    }
                    if (mips.size() != mip_levels) {
                        std::fprintf(file, "texskip %u byte-budget-or-layout\n", slot);
                    } else if (!wait_for_textures()) {
                        std::fprintf(file, "texskip %u gpu-wait\n", slot);
                    } else {
                        raw_bytes_left -= total;
                        for (u32 i = 0; i < mip_levels; ++i) {
                            const auto& mip = mips[i];
                            std::vector<u8> pixels(mip.bytes);
                            if (!texture->backend->readback_slice(
                                    most_detailed_mip + i, 0, pixels.data(), mip.pitch)) {
                                std::fprintf(file, "texskip %u readback-mip-%u\n", slot, i);
                                break;
                            }
                            if (i == 0 && legacy_rgba) {
                                dump_legacy(pixels);
                                legacy_read = true;
                            }
                            char texture_path[768];
                            const int n = std::snprintf(texture_path, sizeof(texture_path),
                                "%s-draw%d-t%u-mip%u.raw", draw_dump_prefix, draw_number,
                                slot, i);
                            if (n <= 0 || static_cast<usize>(n) >= sizeof(texture_path) ||
                                !write_texture(texture_path, pixels)) {
                                std::fprintf(file, "texskip %u output-mip-%u\n", slot, i);
                                break;
                            }
                            const char* slash = std::strrchr(texture_path, '/');
                            std::fprintf(file, "texmip %u %u %u %u %u %u %u %s\n",
                                         slot, format, i, mip.width, mip.height, mip.pitch,
                                         mip.rows, slash != nullptr ? slash + 1 : texture_path);
                        }
                    }
                } else {
                    std::fprintf(file, "texskip %u unsupported-view-or-layout\n", slot);
                }
                // Keep the previous first-mip RGBA/BGRA output for existing tools.
                if (legacy_rgba && !legacy_read && wait_for_textures()) {
                    const u32 pitch = first_width * 4;
                    std::vector<u8> pixels(static_cast<usize>(pitch) * first_height);
                    if (texture->backend->readback_slice(
                            most_detailed_mip, 0, pixels.data(), pitch)) {
                        dump_legacy(pixels);
                    }
                }
            }
            std::fprintf(
                file,
                "t%u_srv=0x%llx texture=0x%llx format=%u "
                "first_mip=%u mips=%u sampler=0x%llx\n",
                slot,
                static_cast<unsigned long long>(srv_address),
                static_cast<unsigned long long>(texture_address),
                format, most_detailed_mip, mip_levels,
                static_cast<unsigned long long>(
                    state.pixel_samplers[slot]));
        }
        // Vertex-stage t#: a GPU-scene draw reads its transforms
        // from structured/typed buffer SRVs the CPU never wrote, so
        // VITREO_D3D11_DUMP_DRAW_VS_BUFFERS=1 reads them back from
        // the GPU (after a wait) into -vtN.bin for an exact replay.
        for (unsigned slot = 0;
             slot < state.vertex_shader_resources.size(); ++slot) {
            const GuestAddr srv_address =
                state.vertex_shader_resources[slot];
            if (srv_address == 0) continue;
            const auto srv = m_shader_resource_views.find_live(srv_address);
            if (srv == nullptr) continue;
            if (srv->buffer == 0) {
                std::fprintf(file,
                             "vt%u_srv=0x%llx texture=0x%llx format=%u\n",
                             slot,
                             static_cast<unsigned long long>(srv_address),
                             static_cast<unsigned long long>(
                                 srv->texture),
                             srv->format);
                continue;
            }
            const auto buffer = m_buffers.find_live(srv->buffer);
            usize bytes = 0;
            if (buffer != nullptr && !metadata_only &&
                switches::d3d11::d3d11_dump_draw_vs_buffers.read_now()) {
                std::vector<u8> data(buffer->desc.byte_width);
                bool read = false;
                if (buffer->backend) {
                    m_backend.wait_idle();
                    read = buffer->backend->read(
                        0, data.data(), data.size());
                }
                if (!read && buffer->shadow.size() == data.size()) {
                    data = buffer->shadow;
                    read = true;
                }
                if (read) {
                    std::snprintf(path, sizeof(path),
                                  "%s-draw%d-vt%u.bin",
                                  draw_dump_prefix, draw_number, slot);
                    if (FILE* out = std::fopen(path, "wb")) {
                        std::fwrite(data.data(), 1, data.size(), out);
                        std::fclose(out);
                        bytes = data.size();
                    }
                }
            }
            std::fprintf(
                file,
                "vt%u_srv=0x%llx buffer=0x%llx bytes=%zu "
                "element_bytes=%u first=%u count=%u format=%u "
                "typed=%d structured=%d\n",
                slot, static_cast<unsigned long long>(srv_address),
                static_cast<unsigned long long>(srv->buffer),
                bytes, srv->element_bytes,
                srv->first_element, srv->num_elements,
                srv->format,
                srv->texture_buffer != nullptr ? 1 : 0,
                buffer != nullptr &&
                        buffer->desc.structure_byte_stride != 0
                    ? 1 : 0);
        }
        std::fclose(file);
    }
}

/// VITREO_D3D11_DUMP_DRAW armed: dump this draw's inputs when it passes
/// the dump's filters and budget (DIAGNOSTIC).
void D3D11Manager::draw_dump_inputs(DrawExec& d, const char* draw_dump_prefix) {
    const char* max_text = switches::d3d11::d3d11_dump_draw_max.read_now();
    const int draw_dump_max = max_text == nullptr || max_text[0] == '\0'
        ? 16 : static_cast<int>(std::clamp(std::strtol(max_text, nullptr, 0), 0L,
                                         static_cast<long>(std::numeric_limits<int>::max())));
    static std::atomic<int> draw_dump_count{0};
    int previous_count = draw_dump_count.load(std::memory_order_relaxed);
    if (previous_count >= draw_dump_max) return;

    const i32 base_vertex = d.base_vertex;
    ContextState& state = d.state;
    const char* ps_bytes_text = switches::d3d11::d3d11_dump_draw_ps_bytes.read_now();
    if (ps_bytes_text != nullptr && ps_bytes_text[0] != '\0') {
        char* end = nullptr;
        const auto ps_bytes = std::strtoull(ps_bytes_text, &end, 0);
        if (end == ps_bytes_text || *end != '\0' || ps_bytes == 0 ||
            d.ps == nullptr || d.ps->bytecode.size() != ps_bytes) return;
    }
    // Optional: only capture draws whose viewport width matches
    // VITREO_D3D11_DUMP_DRAW_VP_W (viewport width in pixels).
    const char* vp_w_text =
        switches::d3d11::d3d11_dump_draw_vp_w.read_now();
    const bool vp_match =
        vp_w_text == nullptr || vp_w_text[0] == '\0' ||
        static_cast<int>(state.viewports[0][2] + 0.5f) ==
            static_cast<int>(std::strtol(vp_w_text, nullptr, 0));
    const char* min_base_text =
        switches::d3d11::d3d11_dump_draw_min_base.read_now();
    const bool base_match =
        min_base_text == nullptr || min_base_text[0] == '\0' ||
        base_vertex >= static_cast<int>(
            std::strtol(min_base_text, nullptr, 0));
    const char* rt_text =
        switches::d3d11::d3d11_dump_draw_rt.read_now();
    const bool rt_match =
        rt_text == nullptr || rt_text[0] == '\0' ||
        state.render_targets[0] == static_cast<GuestAddr>(
            std::strtoull(rt_text, nullptr, 0));
    // VITREO_D3D11_DUMP_DRAW_NO_PS=1 keeps only depth-only draws (a
    // prepass); VITREO_D3D11_DUMP_DRAW_WITH_PS=1 only shaded ones.
    const bool ps_match =
        (!switches::d3d11::d3d11_dump_draw_no_ps.read_now() ||
         state.pixel_shader == 0) &&
        (!switches::d3d11::d3d11_dump_draw_with_ps.read_now() ||
         state.pixel_shader != 0) &&
        // VITREO_D3D11_DUMP_DRAW_WITH_RT=1 / _WITH_DSV=1: only draws with
        // a colour target / a depth-stencil view bound (a base pass, not
        // UI, a prepass or an occlusion box).
        (!switches::d3d11::d3d11_dump_draw_with_rt.read_now() ||
         state.render_targets[0] != 0) &&
        (!switches::d3d11::d3d11_dump_draw_with_dsv.read_now() ||
         state.depth_stencil_view != 0) &&
        // VITREO_D3D11_DUMP_DRAW_WITH_STENCIL=1: only draws whose
        // depth-stencil state enables the stencil test (a base pass that
        // writes stencil, not a prepass that does not).
        (!switches::d3d11::d3d11_dump_draw_with_stencil.read_now() ||
         [&] {
             const auto dss = m_depth_stencil_states.find_live(state.depth_stencil_state);
             return dss != nullptr &&
                    dss->desc.stencil_enable != 0;
         }());
    if (!vp_match || !base_match || !rt_match || !ps_match) return;

    // Check the scene trigger only for eligible draws with budget remaining.
    const char* trigger = switches::d3d11::d3d11_dump_draw_trigger.read_now();
    if (trigger != nullptr && trigger[0] != '\0') {
        FILE* file = std::fopen(trigger, "rb");
        if (file == nullptr) return;
        std::fclose(file);
    }
    do {
        if (previous_count >= draw_dump_max) return;
    } while (!draw_dump_count.compare_exchange_weak(
        previous_count, previous_count + 1, std::memory_order_relaxed));
    const int draw_number = previous_count + 1;
    const bool metadata_only =
        switches::d3d11::d3d11_dump_draw_meta_only.read_now();
    char path[768];
    draw_dump_buffers(d, draw_dump_prefix, draw_number, metadata_only, path);
    draw_dump_description(d, draw_dump_prefix, draw_number, metadata_only, path);
    pipeline_diag("Dumped draw inputs prefix=%s draw=%d", draw_dump_prefix, draw_number);
}

/// The opt-in dumps and traces of a draw about to be submitted. False
/// when a translating deferred context must leave the draw to replay.
bool D3D11Manager::draw_diagnostics(DrawEmit& e) {
    DrawExec& d = e.d;
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    const u32 instance_count = d.instance_count;
    const u32 first_instance = d.first_instance;
    const GuestAddr indirect_args = d.indirect_args;
    const u32 indirect_offset = d.indirect_offset;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    auto& color_targets = d.color_targets;
    const ::vitreo::graphics::PixelFormat color_format = d.color_format;
    auto& blend_enabled = d.blend_enabled;
    auto& write_mask = d.write_mask;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    // Opt-in capture of the frontend-visible draw inputs. This uses the
    // shadow bytes maintained by the D3D11 resource contract, so diagnosing
    // malformed geometry never requires synchronously reading normal GPU
    // buffers or changing submission behavior.
    // Per draw: read the process environment once, not per call.
    const char* const draw_dump_prefix =
        switches::d3d11::d3d11_dump_draw.c_str();
    if (draw_dump_prefix != nullptr && draw_dump_prefix[0] != '\0' &&
        translating) {
        refuse_translation("a draw dump is armed");
        return false;
    }
    if (draw_dump_prefix != nullptr && draw_dump_prefix[0] != '\0') {
        draw_dump_inputs(d, draw_dump_prefix);
    }

    // /tmp/vitreo-draw-dump: the marker-file form of the dump above, to the
    // log (guests launched by a store client do not inherit the environment).
    // One atomic check per draw while the marker is absent.
    if (live_diag::draw_dump_marker().present()) {
        log_draw_dump(state, DrawDumpCall{indexed, count, start_location,
                                          base_vertex, instance_count,
                                          first_instance, indirect_args,
                                          indirect_offset});
    }

    if (pipeline_trace_enabled()) {
    unsigned bound_vertex_streams = 0;
    unsigned bound_vertex_cbs = 0;
    unsigned bound_fragment_cbs = 0;
    unsigned bound_textures = 0;
    unsigned bound_samplers = 0;
    for (const auto* stream : call.vertex_buffers) {
        bound_vertex_streams += stream != nullptr;
    }
    for (const auto* buffer : call.vertex_constant_buffers) {
        bound_vertex_cbs += buffer != nullptr;
    }
    for (const auto* buffer : call.fragment_constant_buffers) {
        bound_fragment_cbs += buffer != nullptr;
    }
    for (u32 slot = 0; slot < ::vitreo::graphics::BACKEND_MAX_TEXTURE_SLOTS; ++slot) {
        bound_textures += call.textures[slot] != nullptr;
        bound_samplers += state.pixel_samplers[slot] != 0;
    }
    pipeline_diag(
        "Draw state indexed=%u rt=0x%llx target=%p fmt=%u viewport="
        "(%.1f,%.1f %.1fx%.1f %.3f..%.3f) scissor=%u "
        "streams=%u vcb=%u fcb=%u textures=%u samplers=%u "
        "blend=%u write=0x%x topology=%u tex0=%p srv0=0x%llx "
        "srv0_tex=0x%llx rt0_tex=0x%llx",
        indexed ? 1u : 0u,
        static_cast<unsigned long long>(state.render_targets[0]),
        // The backend object actually rendered into. A flip-model Present
        // rotates this pointer inside the same guest Texture2D, so it is the
        // only way to tell "drew into the presented allocation" from "drew
        // into the one that just rotated out".
        static_cast<const void*>(color_targets[0]),
        static_cast<unsigned>(color_format), call.viewport[0],
        call.viewport[1], call.viewport[2], call.viewport[3],
        call.viewport[4], call.viewport[5],
        call.scissor_enabled ? 1u : 0u, bound_vertex_streams,
        bound_vertex_cbs, bound_fragment_cbs, bound_textures,
        bound_samplers, blend_enabled ? 1u : 0u, write_mask,
        state.primitive_topology,
        // Which texture the draw samples in slot 0. A composite that
        // targets the right allocation can still produce black by sampling
        // one that was never rendered into, and the target alone cannot
        // distinguish those two.
        static_cast<const void*>(call.textures[0]),
        // Guest-side identity of what slot 0 samples, and of the render
        // target. If the composite's SRV names the same guest texture that
        // the scene passes rendered into, then a mismatch in the backend
        // pointers is our view->allocation resolution; if the guest texture
        // differs too, the guest bound something else.
        static_cast<unsigned long long>(state.pixel_shader_resources[0]),
        static_cast<unsigned long long>(
            m_shader_resource_views.contains(state.pixel_shader_resources[0])
                ? m_shader_resource_views.at(state.pixel_shader_resources[0])
                      .texture
                : 0u),
        static_cast<unsigned long long>(
            m_render_target_views.contains(state.render_targets[0])
                ? m_render_target_views.at(state.render_targets[0]).texture
                : 0u));
    }
    // Discriminator for compositor coverage: the vertex shader multiplies Y
    // by DriverConstants.clipControlOrigin (cb1[3].z). Dump those shadow
    // floats so a black Present can be attributed to zero constant buffers
    // versus a later GPU path, without changing submission behavior.
    if (static_cast<int>(state.viewports[0][2] + 0.5f) == 700) {
        static int vcb_float_dumps = 0;
        if (vcb_float_dumps < 8) {
            ++vcb_float_dumps;
            for (unsigned slot = 0;
                 slot < state.vertex_constant_buffers.size(); ++slot) {
                const GuestAddr address = state.vertex_constant_buffers[slot];
                if (address == 0) continue;
                auto buffer = m_buffers.find_live(address);
                if (buffer == nullptr ||
                    buffer->shadow.size() < 16) {
                    continue;
                }
                const auto* f = reinterpret_cast<const float*>(
                    buffer->shadow.data());
                const usize nfloat =
                    buffer->shadow.size() / sizeof(float);
                const usize show = nfloat < 16 ? nfloat : 16;
                char line[512];
                usize used = 0;
                used += static_cast<usize>(std::snprintf(
                    line + used, sizeof(line) - used,
                    "VCB slot=%u bytes=%zu floats:", slot,
                    buffer->shadow.size()));
                for (usize i = 0; i < show && used + 24 < sizeof(line); ++i) {
                    used += static_cast<usize>(std::snprintf(
                        line + used, sizeof(line) - used, " %g",
                        static_cast<double>(f[i])));
                }
                if (buffer->shadow.size() >= 64) {
                    const float* c3 = f + 12; // cb1[3]
                    used += static_cast<usize>(std::snprintf(
                        line + used, sizeof(line) - used,
                        " | c3=(%g,%g,%g,%g)",
                        static_cast<double>(c3[0]),
                        static_cast<double>(c3[1]),
                        static_cast<double>(c3[2]),
                        static_cast<double>(c3[3])));
                }
                pipeline_diag("%s", line);
            }
            pipeline_diag(
                "SRV mips: tex0_mipmaps_enabled=%u",
                call.samplers[0].mipmaps_enabled ? 1u : 0u);
            // Dump the first few floats of each bound vertex stream so a
            // collapsed compositor quad can be distinguished from a CB bug.
            for (unsigned slot = 0; slot < state.vertex_buffers.size();
                 ++slot) {
                const GuestAddr address = state.vertex_buffers[slot];
                if (address == 0) continue;
                auto buffer = m_buffers.find_live(address);
                if (buffer == nullptr ||
                    buffer->shadow.size() < 16) {
                    continue;
                }
                const u32 stride = state.vertex_buffer_strides[slot] != 0
                    ? state.vertex_buffer_strides[slot]
                    : 16u;
                const u32 offset = state.vertex_buffer_offsets[slot];
                const auto* base = buffer->shadow.data();
                const usize bytes = buffer->shadow.size();
                char line[512];
                usize used = static_cast<usize>(std::snprintf(
                    line, sizeof(line),
                    "VB slot=%u stride=%u offset=%u count=%u:", slot, stride,
                    offset, count));
                for (u32 v = 0; v < 4 && v < count; ++v) {
                    const usize at =
                        static_cast<usize>(offset) +
                        static_cast<usize>(v) * stride;
                    if (at + sizeof(float) * 4 > bytes) break;
                    const auto* f =
                        reinterpret_cast<const float*>(base + at);
                    used += static_cast<usize>(std::snprintf(
                        line + used, sizeof(line) - used,
                        " v%u=(%g,%g,%g,%g)", v,
                        static_cast<double>(f[0]),
                        static_cast<double>(f[1]),
                        static_cast<double>(f[2]),
                        static_cast<double>(f[3])));
                }
                pipeline_diag("%s", line);
            }
        }
    }
    return true;
}

/// The rasterizer state, depth bias and the fixed-function push values.
void D3D11Manager::draw_raster_state(DrawEmit& e) {
    DrawExec& d = e.d;
    DrawVariant* const variant = d.variant;
    ContextState& state = d.state;
    const bool line_quad_pass = d.line_quad_pass;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    auto& color_array_sizes = d.color_array_sizes;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const u32 depth_array_size = d.depth_array_size;
    const bool color0_bound = d.color0_bound;
    const ::vitreo::graphics::BackendPrimitiveClass input_class = d.input_class;
    const ::vitreo::graphics::PixelFormat depth_format = d.depth_format;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    auto& fragment_push = e.fragment_push;
    auto& vertex_push = e.vertex_push;
    if (state.rasterizer_state != 0) {
        auto rs = m_rasterizer_states.find_live(state.rasterizer_state);
        if (rs != nullptr) {
            call.front_counter_clockwise =
                rs->desc.front_counter_clockwise != 0;
            call.fill_mode = rs->desc.fill_mode == 2u
                                 ? ::vitreo::graphics::BackendFillMode::Lines
                                 : ::vitreo::graphics::BackendFillMode::Fill;
            call.depth_clip_enabled =
                rs->desc.depth_clip_enable != 0;
            call.depth_bias = static_cast<float>(rs->desc.depth_bias);
            call.depth_bias_slope_scale =
                rs->desc.slope_scaled_depth_bias;
            call.depth_bias_clamp = rs->desc.depth_bias_clamp;
            switch (rs->desc.cull_mode) {
            case 2:
                call.cull_mode = ::vitreo::graphics::BackendCullMode::Front;
                break;
            case 3:
                call.cull_mode = ::vitreo::graphics::BackendCullMode::Back;
                break;
            default:
                call.cull_mode = ::vitreo::graphics::BackendCullMode::None;
                break;
            }
            // Learn D3D11_RASTERIZER_DESC: lines -- and wireframe edges,
            // which rasterize as lines (D3D11.3 15.13) -- are quadrilaterals
            // with MultisampleEnable, and alpha-antialiased (coverage into
            // alpha, 15.14.1) with AntialiasedLineEnable alone. Metal draws
            // only aliased lines; execute_line_quads and geometry_expand
            // draw the rectangles, and what reaches here in such a mode is
            // what they cannot serve (indirect draws, tessellation output,
            // triangles with adjacency in WIREFRAME).
            const bool draws_lines =
                !line_quad_pass &&
                (input_class == ::vitreo::graphics::BackendPrimitiveClass::Line ||
                 (input_class == ::vitreo::graphics::BackendPrimitiveClass::Triangle &&
                  rs->desc.fill_mode == 2u));
            if (draws_lines && (rs->desc.multisample_enable != 0 ||
                                rs->desc.antialiased_line_enable != 0)) {
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED d3d11!Draw: "
                                 "quadrilateral (MultisampleEnable) or "
                                 "alpha-antialiased (AntialiasedLineEnable) "
                                 "lines of an indirect draw, tessellation "
                                 "output or adjacency WIREFRAME triangles "
                                 "are drawn aliased\n");
                }
            }
            // D3D11.3 15.7: the default (and every unset) scissor rect is
            // the empty {0,0,0,0}, so ScissorEnable with no rect set draws
            // nothing (measured, d3d11_a07_rs_probe `R3 scissor on, no rect
            // set`); RSSetScissorRects(0, ...) left state.scissor_rects zero.
            call.scissor_enabled = rs->desc.scissor_enable != 0;
        }
    }
    // Pass C of lines drawn as rectangles (execute_line_quads): they are
    // lines to D3D -- never culled (a wireframe triangle's facing was
    // applied by the vertex shader) and always filled -- and a line takes no
    // depth bias (measured, d3d11_a07_rs_probe `R4 ... line`) while a
    // wireframe edge keeps its triangle's (`R4 ... wireframe`).
    if (line_quad_pass) {
        call.cull_mode = ::vitreo::graphics::BackendCullMode::None;
        call.fill_mode = ::vitreo::graphics::BackendFillMode::Fill;
        if (variant->line_quad_divisor == 2) {
            call.depth_bias = 0.0f;
            call.depth_bias_slope_scale = 0.0f;
            call.depth_bias_clamp = 0.0f;
        }
    }
    // D3D11.3 15.10, UNORM depth: Bias = DepthBias * r, r the smallest
    // representable step (1/(2^24 - 1) for D24, 1/65535 for D16), for every
    // z. D24_UNORM_S8_UINT lives in Depth32Float_Stencil8 on Apple GPUs and
    // gets Metal's float rule, DepthBias * 2^(exponent(max z) - 23) -- half
    // the bias at z = .25 (measured, d3d11_a07_rs_probe `R4 D24S8`) -- and
    // Metal's own Depth16Unorm constant lands a unit or two off (`R4 D16`).
    // So the constant part moves to the vertex stages as a clip-space depth
    // offset (exact: z_ndc + o for every vertex is window z + o * (MaxDepth -
    // MinDepth)), and Metal keeps the slope part, with its clamp re-based so
    // min/max(Clamp, k + slope) comes out whole. Only triangles are biased
    // (15.10), wireframe included.
    const bool unorm16_depth = depth_format == ::vitreo::graphics::PixelFormat::D16Unorm;
    if ((depth_format == ::vitreo::graphics::PixelFormat::D24Unorm_S8Uint ||
         unorm16_depth) &&
        (call.depth_bias != 0.0f || call.depth_bias_slope_scale != 0.0f)) {
        const float r = unorm16_depth ? 1.0f / 65535.0f : 1.0f / 16777215.0f;
        const float constant = call.depth_bias * r;
        const float slope = call.depth_bias_slope_scale;
        const float clamp = call.depth_bias_clamp;
        float offset = constant;
        float metal_clamp = 0.0f;
        float metal_slope = slope;
        if (clamp != 0.0f && slope == 0.0f) {
            offset = clamp > 0.0f ? std::min(clamp, constant)
                                  : std::max(clamp, constant);
        } else if (clamp != 0.0f) {
            // min(C, k + s) = k + min(C - k, s) (C > 0; max for C < 0).
            // Metal's clamp is a min only while positive and a max only
            // while negative, so C - k on the wrong side of 0 is exact only
            // when the slope term's sign settles it: s >= 0 >= C - k gives C.
            const float rebased = clamp - constant;
            if (clamp > 0.0f ? rebased > 0.0f : rebased < 0.0f) {
                metal_clamp = rebased;
            } else if (clamp > 0.0f ? slope > 0.0f : slope < 0.0f) {
                offset = clamp;
                metal_slope = 0.0f;
            } else {
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr,
                                 "[vitreo] UNIMPLEMENTED d3d11!Draw: D24 "
                                 "DepthBias*r beyond DepthBiasClamp with an "
                                 "opposing SlopeScaledDepthBias\n");
                }
                metal_clamp = rebased;
            }
        }
        if (input_class == ::vitreo::graphics::BackendPrimitiveClass::Triangle) {
            const float range = state.viewports[0][5] - state.viewports[0][4];
            vertex_push.depth_offset = range != 0.0f ? offset / range : 0.0f;
        }
        call.depth_bias = 0.0f;
        call.depth_bias_slope_scale = metal_slope;
        call.depth_bias_clamp = metal_clamp;
    }
    // D3D11.3 17.18: a vertex-stage SV_RenderTargetArrayIndex outside the
    // bound views selects slice 0 (Metal clamps to the last); the shader
    // applies it from the views' slice count (all bound views have one,
    // checked above).
    {
        const u32 layers = color0_bound ? color_array_sizes[0]
                           : depth != nullptr ? depth_array_size
                                              : 0u;
        vertex_push.layer_state = {};
        if (layers != 0) {
            vertex_push.layer_state[0] = ::vitreo::graphics::kLayerLimitKnown | layers;
        }
    }
    // The pixel shader's fixed-function inputs: SampleMask (applied by a
    // coverage-writing variant, see ps_sample_mask above) and viewport 0's
    // depth range for the SV_Depth clamp.
    fragment_push.sample_mask = state.sample_mask;
    fragment_push.depth_min = state.viewports[0][4];
    fragment_push.depth_max = state.viewports[0][5];
    if (call.viewports != nullptr && !pixel_shader_disabled &&
        ps->writes_depth) {
        // The clamp reads one range; a primitive routed to another viewport
        // with a different one would be clamped to viewport 0's.
        for (u32 i = 1; i < state.viewport_count; ++i) {
            if (state.viewports[i][4] == fragment_push.depth_min &&
                state.viewports[i][5] == fragment_push.depth_max) {
                continue;
            }
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr,
                             "[vitreo] UNIMPLEMENTED d3d11!Draw: SV_Depth "
                             "clamp with per-viewport depth ranges (viewport "
                             "0's is used)\n");
            }
            break;
        }
    }
    pipeline_diag("Raster state cull=%u front_ccw=%u",
                  static_cast<unsigned>(call.cull_mode),
                  call.front_counter_clockwise ? 1u : 0u);
}

/// The depth-stencil state (and the armed depth dump). False when a
/// translating deferred context must leave the draw to replay.
bool D3D11Manager::draw_depth_stencil_state(DrawEmit& e) {
    DrawExec& d = e.d;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const u32 depth_mip_slice = d.depth_mip_slice;
    const u32 depth_array_slice = d.depth_array_slice;
    const u32 depth_view_flags = d.depth_view_flags;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    // ---- native-state: the bound depth-stencil object, for
    // settle_native_states (null: the NULL default state).
    const DepthStencilState* draw_dss = nullptr;
    // ---- end of native-state
    if (state.depth_stencil_state == 0) {
        // Learn OMSetDepthStencilState / D3D11_DEPTH_STENCIL_DESC: NULL binds
        // the default state -- DepthEnable TRUE, DepthWriteMask all,
        // DepthFunc LESS, StencilEnable FALSE (masks 0xFF, ops KEEP, func
        // ALWAYS).
        call.depth_test_enabled = true;
        call.depth_write_enabled =
            (depth_view_flags & d3d11::DSV_READ_ONLY_DEPTH) == 0;
        call.depth_compare = ::vitreo::graphics::BackendCompare::Less;
        call.stencil_test_enabled = false;
        call.stencil_read_mask = 0xFFu;
        call.stencil_write_mask = 0xFFu;
        const ::vitreo::graphics::BackendStencilFaceDesc keep_always{
            ::vitreo::graphics::BackendStencilOperation::Keep,
            ::vitreo::graphics::BackendStencilOperation::Keep,
            ::vitreo::graphics::BackendStencilOperation::Keep,
            ::vitreo::graphics::BackendCompare::Always,
        };
        call.front_stencil = keep_always;
        call.back_stencil = keep_always;
    }
    if (state.depth_stencil_state != 0) {
        auto dss = m_depth_stencil_states.find_live(state.depth_stencil_state);
        if (dss != nullptr) {
            draw_dss = &(*dss);  // native-state
            call.depth_test_enabled = dss->desc.depth_enable != 0;
            // D3D11.3 17.9: "When DepthEnable is false, depth test and depth
            // buffer write are not performed, regardless of any other
            // settings."
            call.depth_write_enabled =
                dss->desc.depth_enable != 0 &&
                dss->desc.depth_write_mask != 0 &&
                (depth_view_flags & d3d11::DSV_READ_ONLY_DEPTH) == 0;
            call.depth_compare =
                compare_from_d3d11(dss->desc.depth_func);
            call.stencil_test_enabled =
                dss->desc.stencil_enable != 0;
            call.stencil_read_mask = dss->desc.stencil_read_mask;
            call.stencil_write_mask =
                (depth_view_flags & d3d11::DSV_READ_ONLY_STENCIL) == 0
                    ? dss->desc.stencil_write_mask
                    : 0;
            call.stencil_reference = state.stencil_ref & 0xFFu;
            call.front_stencil = {
                stencil_op_from_d3d11(
                    dss->desc.front_stencil_fail_op),
                stencil_op_from_d3d11(
                    dss->desc.front_stencil_depth_fail_op),
                stencil_op_from_d3d11(
                    dss->desc.front_stencil_pass_op),
                compare_from_d3d11(dss->desc.front_stencil_func),
            };
            call.back_stencil = {
                stencil_op_from_d3d11(
                    dss->desc.back_stencil_fail_op),
                stencil_op_from_d3d11(
                    dss->desc.back_stencil_depth_fail_op),
                stencil_op_from_d3d11(
                    dss->desc.back_stencil_pass_op),
                compare_from_d3d11(dss->desc.back_stencil_func),
            };
        }
    }
    // Diagnostic: VITREO_D3D11_DUMP_DEPTH_AT_STENCIL_DRAW=<path> writes the
    // depth plane the FIRST stencil-enabled, read-only-depth draw (a deferred
    // base pass) is about to test against: float32 texels after a 16-byte
    // header {w, h, 0, 0}. Measures what the GREATER_EQUAL test sees, not
    // what a later pass left behind.
    static const std::string depth_dump_path = [] {
        const char* path =
            switches::d3d11::d3d11_dump_depth_at_stencil_draw.c_str();
        return std::string(path != nullptr ? path : "");
    }();
    if (!depth_dump_path.empty() && translating) {
        refuse_translation("a depth dump is armed");
        return false;
    }
    if (!depth_dump_path.empty() && depth != nullptr &&
        call.stencil_test_enabled && call.depth_test_enabled &&
        (depth_view_flags & d3d11::DSV_READ_ONLY_DEPTH) != 0) {
        const char* depth_dump = depth_dump_path.c_str();
        static bool dumped = false;
        // Optional gate: with _TRIGGER set, wait until that file exists so the
        // dump lands in the frame of interest, not the first loading frame.
        bool armed = true;
        if (const char* trigger =
                switches::d3d11::d3d11_dump_depth_at_stencil_draw_trigger
                    .read_now();
            trigger != nullptr && trigger[0] != '\0') {
            FILE* probe_file = std::fopen(trigger, "rb");
            armed = probe_file != nullptr;
            if (probe_file != nullptr) std::fclose(probe_file);
        }
        if (!dumped && armed) {
            dumped = true;
            const auto& dd = depth->desc();
            std::vector<float> plane(static_cast<usize>(dd.width) * dd.height);
            m_backend.wait_idle();
            const bool ok = depth->readback_depth_stencil_plane(
                depth_mip_slice, depth_array_slice, false, plane.data(),
                dd.width * 4u);
            if (FILE* out = std::fopen(depth_dump, "wb")) {
                const u32 header[4] = {dd.width, dd.height, 0u, 0u};
                std::fwrite(header, sizeof(header), 1, out);
                std::fwrite(plane.data(), 4, plane.size(), out);
                std::fclose(out);
            }
            pipeline_diag("Dumped depth before first stencil draw -> %s (%s)",
                          depth_dump, ok ? "ok" : "readback failed");
        }
    }
    e.draw_dss = draw_dss;
    return true;
}

/// What an emulation pass's draw replaces in the call. False when the
/// mesh draw's geometry-stage bindings are unavailable.
bool D3D11Manager::draw_variant_overrides(DrawEmit& e) {
    DrawExec& d = e.d;
    const GuestAddr context = d.context;
    DrawVariant* const variant = d.variant;
    const bool is_capture = d.is_capture;
    const bool is_mesh_geometry = d.is_mesh_geometry;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    auto& vertex_push = e.vertex_push;
    auto& mesh_push = e.mesh_push;
    auto& mesh_draw = e.mesh_draw;
    if (is_geometry_output) {
        // Pass C: a list of the expanded vertices, read from the expansion
        // buffer as the pass-through shader's t0, counted by the GPU.
        call.topology = variant->topology;
        call.vertex_buffer = nullptr;
        call.vertex_buffers.fill(nullptr);
        call.index_buffer = nullptr;
        call.index_count = 0;
        call.base_vertex = 0;
        call.first_vertex = 0;
        // Every invocation's whole region; the pass-through culls the slots
        // an invocation did not write.
        call.vertex_count = variant->vertex_count;
        call.instance_count = 1;
        call.first_instance = 0;
        call.indirect.buffer = nullptr;
        call.indirect.offset = 0;
        call.vertex_descriptor_tables.fill(nullptr);
        call.vertex_srv_buffers[0] = variant->buffer;
        call.vertex_srv_buffer_offsets[0] = variant->offset;
        // Dense records (a domain shader's) have no counts to cull by; the
        // shader still declares the binding.
        call.vertex_srv_buffers[1] =
            variant->counts != nullptr ? variant->counts : variant->buffer;
        call.vertex_srv_buffer_offsets[1] =
            variant->counts != nullptr ? variant->counts_offset : 0u;
        if (variant->line_params != nullptr) {
            // A line-quad pass's LineQuadParams.
            call.vertex_srv_buffers[2] = variant->line_params;
            call.vertex_srv_buffer_offsets[2] = 0;
        }
        if (variant->index_buffer != nullptr) {
            // The tessellator's connectivity: 32-bit record indices.
            call.index_buffer = variant->index_buffer;
            call.index_32bit = true;
            call.index_buffer_offset = variant->index_offset;
            call.index_count = variant->vertex_count;
            call.vertex_count = 0;
        }
        if (variant->indirect.active()) {
            call.indirect.buffer = variant->indirect.args;
            call.indirect.offset = variant->indirect.offset;
            call.indirect_index_span_proven = variant->indirect_index_span_proven;
        }
    }
    if (is_mesh_geometry && !bind_geometry_mesh_stage(context, *variant, call,
                                                      vertex_push.depth_offset,
                                                      mesh_push, mesh_draw)) {
        pipeline_diag("Draw skipped: geometry-stage bindings for the mesh");
        return false;
    }
    if (is_tessellated) {
        // The patch draw: no input assembler at all. The domain shader reads
        // the hull kernel's output buffers at the expansion window.
        call.vertex_buffer = nullptr;
        call.vertex_buffers.fill(nullptr);
        call.index_buffer = nullptr;
        call.index_count = 0;
        call.vertex_count = 0;
        call.indirect.buffer = nullptr;
        call.tessellation_factors = variant->tess_factors;
        call.patch_count = variant->patch_count;
        call.patch_control_points = variant->patch_control_points;
        call.instance_count = 1;
        call.first_instance = 0;
        constexpr unsigned window = ::vitreo::graphics::BACKEND_GS_EXPANSION_BUFFER_BASE -
                                    ::vitreo::graphics::BACKEND_VERTEX_BUFFER_BASE;
        static_assert(window == 0, "the expansion window is the IA window");
        call.vertex_buffers[1] = variant->tess_control_points;
        call.vertex_buffers[2] = variant->tess_control;
        call.vertex_buffers[4] = variant->tess_patch_constants;
        call.vertex_buffer_offsets.fill(0);
    }
    if (is_capture) {
        // Nothing is rasterized; keep the fixed-function state from asking
        // anything of the 1x1 target.
        call.viewport = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
        call.scissor_enabled = false;
        call.depth_test_enabled = false;
        call.depth_write_enabled = false;
        call.stencil_test_enabled = false;
    }
    return true;
}

/// The render pass, the backend draw and its bookkeeping.
void D3D11Manager::draw_submit(DrawEmit& e) {
    DrawExec& d = e.d;
    const GuestAddr context = d.context;
    const bool indexed = d.indexed;
    const u32 count = d.count;
    const u32 start_location = d.start_location;
    const i32 base_vertex = d.base_vertex;
    DrawVariant* const variant = d.variant;
    ImmediateScratch& scratch = d.scratch;
    const bool translating = d.translating;
    ContextState& state = d.state;
    StatisticsDraw& statistics = d.statistics;
    const bool is_capture = d.is_capture;
    const bool is_mesh_geometry = d.is_mesh_geometry;
    const bool capture_offscreen = d.capture_offscreen;
    const bool is_geometry_output = d.is_geometry_output;
    const bool is_tessellated = d.is_tessellated;
    VertexShader* const vs = d.vs;
    PixelShader* const ps = d.ps;
    const bool pixel_shader_disabled = d.pixel_shader_disabled;
    auto& color_targets = d.color_targets;
    auto& color_formats = d.color_formats;
    auto& color_mip_slices = d.color_mip_slices;
    auto& color_array_slices = d.color_array_slices;
    auto& color_array_sizes = d.color_array_sizes;
    auto& color_targets_3d = d.color_targets_3d;
    auto& color_depth_planes = d.color_depth_planes;
    auto& color_view_formats = d.color_view_formats;
    auto& buffer_target_views = d.buffer_target_views;
    ::vitreo::graphics::BackendTexture2D* const depth = d.depth;
    const u32 depth_mip_slice = d.depth_mip_slice;
    const u32 depth_array_slice = d.depth_array_slice;
    const u32 depth_array_size = d.depth_array_size;
    const bool attachmentless = d.attachmentless;
    const u32 vs_twins = d.vs_twins;
    const u32 vs_rgb32 = d.vs_rgb32;
    const u32 vs_ms1 = d.vs_ms1;
    const u32 vs_minmax = d.vs_minmax;
    const unsigned sample_count = d.sample_count;
    const std::shared_ptr<::vitreo::graphics::BackendBuffer>& pixel_statistics = d.pixel_statistics;
    const std::string& fragment_source = *d.fragment_source;
    const unsigned target_width = d.target_width;
    const unsigned target_height = d.target_height;
    auto& write_masks = d.write_masks;
    const u64 pipeline_key = d.pipeline_key;
    const bool specialize_vertex_inputs = d.specialize_vertex_inputs;
    ::vitreo::graphics::BackendDrawCall& call = e.call;
    const bool native_states = e.native_states;
    ::vitreo::graphics::BackendNativeStates& native = e.native;
    const bool centre_forced_sample = e.centre_forced_sample;
    const bool per_pixel_lines = e.per_pixel_lines;
    const bool sampler_memo = e.sampler_memo;
    const DepthStencilState* const draw_dss = e.draw_dss;
    const auto refuse_translation = [&scratch](const char* why) {
        if (scratch.translate_reject == nullptr) scratch.translate_reject = why;
    };
    ::vitreo::graphics::BackendRenderPassDesc pass_desc{};
    pass_desc.color_targets = color_targets;
    pass_desc.color_formats = color_formats;
    pass_desc.color_targets_3d = color_targets_3d;
    pass_desc.color_depth_planes = color_depth_planes;
    pass_desc.color_levels = color_mip_slices;
    pass_desc.color_slices = color_array_slices;
    pass_desc.color_array_sizes = color_array_sizes;
    pass_desc.preserve_color_contents = true;
    pass_desc.depth_stencil_target = depth;
    pass_desc.depth_level = depth_mip_slice;
    pass_desc.depth_slice = depth_array_slice;
    pass_desc.depth_array_size = depth_array_size;
    if (attachmentless) {
        pass_desc.attachmentless_width = target_width;
        pass_desc.attachmentless_height = target_height;
        pass_desc.attachmentless_samples = sample_count;
    }
    pass_desc.center_sample_positions = centre_forced_sample ||
                                        per_pixel_lines;
    // OCCLUSION queries building on this context count the samples this
    // draw passes (a capture draw rasterizes nothing).
    if (!capture_offscreen) {  // An in-pass capture adds no samples
        pass_desc.occlusion_counter = occlusion_counter_for_draw(context);
    }
    if (translating &&
        (pass_desc.occlusion_counter != nullptr || pixel_statistics ||
         statistics.active ||
         std::any_of(buffer_target_views.begin(), buffer_target_views.end(),
                     [](GuestAddr view) { return view != 0; }))) {
        // deferred_draw_ineligible refuses these first.
        refuse_translation("a query counter or a buffer render target");
        return;
    }
    // A buffer target's proxy takes the buffer's current contents, so the
    // pass loads (and blends over) what the window holds.
    for (const GuestAddr view : buffer_target_views) {
        if (view == 0) continue;
        if (!sync_buffer_render_target(m_render_target_views.at(view), true)) {
            pipeline_diag("Draw skipped: a buffer render target could not be "
                          "filled");
            return;
        }
    }
    auto pass = m_backend.create_render_pass_standalone(pass_desc);
    if (!pass || !pass->valid()) {
        pipeline_reject_diag(
            "render pass creation failed rt=0x%llx dsv=0x%llx",
            static_cast<unsigned long long>(state.render_targets[0]),
            static_cast<unsigned long long>(state.depth_stencil_view));
        pipeline_diag("Draw skipped: create_render_pass_standalone failed");
        return;
    }
    // ---- state census (VITREO_D3D11_STATE_CENSUS=1, DIAGNOSTIC).
    if (d3d11_census::enabled) [[unlikely]] {
        census_backend_draw(context, variant != nullptr, pipeline_key,
                            pass_desc, call);
    }
    // ---- end state census
    // ---- native-state: last, after every override of the call.
    if (native_states) {
        settle_native_states(scratch, call, native, draw_dss,
                             sampler_memo && !d3d11::draw_memo::verify());
    }
    // ---- end of native-state
    // Certify descriptor-table resources from the original DXBC proofs.
    // Vertex-input specialization and the dedicated statistics/capture
    // buffers do not write those tables. useResource(Write) on a table the
    // shader only reads makes Metal hazard every bound texture, which
    // flushes tile memory between draws. Generated variants and real UAV
    // shaders stay writable.
    const bool fragment_is_original =
        ps != nullptr && !pixel_shader_disabled &&
        &fragment_source == &ps->msl_source;
    const d3d11::ReadOnlyIndirectDrawProof read_only_proof{
        vs != nullptr &&
            vs->binding_layout.original_resources_read_only,
        ps != nullptr &&
            ps->binding_layout.original_resources_read_only,
        d3d11::descriptor_table_matches_original_proof(
            variant != nullptr, specialize_vertex_inputs, vs_twins, vs_rgb32,
            vs_ms1, vs_minmax, pixel_shader_disabled, fragment_is_original),
        state.geometry_shader == 0 && state.hull_shader == 0 &&
            state.domain_shader == 0 && !is_capture && !is_geometry_output &&
            !is_tessellated && !is_mesh_geometry,
        std::all_of(state.stream_out_targets.begin(), state.stream_out_targets.end(),
                    [](auto target) { return target == 0; }),
        true,
        call.tessellation_factors == nullptr &&
            !call.mesh_active()};
    call.indirect_resources_read_only = read_only_proof.valid();
    {
        bool any_mask = false;
        for (unsigned mask : write_masks) {
            if ((mask & 0xFu) != 0) any_mask = true;
        }
        // A disabled pixel shader, or a write mask of zero on every target,
        // cannot change colour attachments. The pass merger keeps sampling
        // those attachments in the same encoder until a draw can.
        call.writes_color = !pixel_shader_disabled && any_mask;
    }
    u32 watched_slot = ::vitreo::graphics::BACKEND_MAX_RENDER_TARGETS;
    // DIAGNOSTIC: the pixel history is the process's (m_diag_mutex), held
    // from the baseline readback until this draw is recorded into it.
    std::unique_lock<std::mutex> pixel_history_lock;
    if (m_pixel_history_armed.load(std::memory_order_relaxed) &&
        call.writes_color) [[unlikely]] {
        pixel_history_lock = std::unique_lock<std::mutex>(m_diag_mutex);
    }
    if (pixel_history_lock.owns_lock() && m_pixel_history.remaining != 0)
        [[unlikely]] {
        for (u32 slot = 0; slot < color_targets.size(); ++slot) {
            if (color_targets[slot] == nullptr || color_mip_slices[slot] != 0 ||
                color_array_slices[slot] != 0 || (write_masks[slot] & 0xfu) == 0) {
                continue;
            }
            auto view = m_render_target_views.find_live(state.render_targets[slot]);
            if (view != nullptr &&
                view->texture == m_pixel_history.texture) {
                if (begin_pixel_history_draw(state, *color_targets[slot],
                                             color_view_formats[slot])) {
                    watched_slot = slot;
                }
                break;
            }
        }
    }
    const bool drew = pass->draw(call);
    const bool ended = pass->end();
    if (drew && ended && watched_slot < color_targets.size()) [[unlikely]] {
        record_pixel_history_draw(state, *color_targets[watched_slot],
                                  watched_slot, color_view_formats[watched_slot]);
    }
    if (pixel_history_lock.owns_lock()) pixel_history_lock.unlock();
    for (const GuestAddr view : buffer_target_views) {
        if (view == 0) continue;
        if (!sync_buffer_render_target(m_render_target_views.at(view),
                                       false)) {
            pipeline_diag("a buffer render target's result could not be "
                          "copied back");
        }
    }
    if (variant != nullptr) variant->submitted = drew && ended;
    // The draw counted its pixel-shader invocations into the statistics
    // record, and the primitives dispatch clips its captured vertices into
    // it: the queries wait for the generation those went into, read now.
    const bool statistics_recorded =
        pixel_statistics != nullptr || statistics.active;
    if (drew && ended) finish_statistics_draw(statistics);
    if (statistics_recorded) note_statistics_recorded(context);
    if (!drew || !ended) {
        // Counted with the skips (the reject line prints only under
        // VITREO_D3D11_REJECT_DIAG).
        d3d11_skip_stat("Draw failed: the backend did not record the draw "
                        "or end its pass");
        pipeline_reject_diag("backend draw failed drew=%u ended=%u rt=0x%llx",
                             drew ? 1u : 0u, ended ? 1u : 0u,
                             static_cast<unsigned long long>(
                                 state.render_targets[0]));
    }
    if (drew && ended && !translating) {
        // Count the draw where it actually reaches the backend, matching the
        // D3D9 frontend. Without this the load-phase heartbeat reports
        // draws=0 for every D3D11 guest. (A translated draw is counted when
        // its list splices it: execute_command_list.)
        diagnostics::phase_mark(diagnostics::LoadPhase::FirstDraw);
        diagnostics::phase_note_draw();
        note_immediate_gpu_work(context, scratch);
    }
    if (d3d11_skip_stats_enabled()) note_draw_encode_counts();
    pipeline_diag(
        "Draw%s count=%u start=%u base=%d -> %s",
        indexed ? "Indexed" : "", count, start_location, base_vertex,
        (drew && ended) ? "submitted" : "failed");
}

bool D3D11Manager::draw_compile_may_release_lock(GuestAddr context) {
    if (!switches::d3d11::d3d11_draw_unlock.enabled()) return false;
    // Split mode: a draw holds its context's lane, never a lock another
    // device's calls wait for, so the "exactly one device" condition goes;
    // PureWorkUnlock gives nothing up under a lane.
    if (graphics_locks::split_locks()) return true;
    if (m_devices.size() != 1) return false;
    const Device* device = find_device(context);
    return device != nullptr && !device->multithread_protected();
}

void D3D11Manager::execute_draw(GuestAddr context, bool indexed,
                                u32 count, u32 start_location,
                                i32 base_vertex, u32 instance_count,
                                u32 first_instance,
                                GuestAddr indirect_args, u32 indirect_offset,
                                DrawVariant* variant,
                                const IndirectDraw& host_indirect) {
    const bool guest_draw = std::exchange(t_draw_may_release_lock, false);
    // The context's own scratch: a nested emulation draw finds the same one,
    // since it draws on the same context.
    ImmediateScratch& scratch = scratch_for(context);
    scratch.draw_memo_mask = d3d11::draw_memo::active_mask();  // d3d11_draw_memo.hpp
    // Deferred translation (translate_deferred_draw): what would read or
    // write a record field another context owns, or needs work only the
    // executing context may do, ends the translation instead; the draw is
    // then replayed when its list executes.
    const bool translating = scratch.translating;
    auto state_it = m_context_states.find(context);
    if (state_it == m_context_states.end()) {
        pipeline_diag("Draw skipped: no context state");
        return;
    }
    // An indirect draw has no CPU-side counts to check: the GPU wrote them and
    // zero is a legal value for it to have written. Only a direct draw can be
    // rejected here.
    // Vitreo's own argument blocks (DrawAuto's, an emulation pass's) come
    // as a backend buffer; a guest's as its DRAWINDIRECT_ARGS buffer.
    const ::vitreo::graphics::BackendBuffer* indirect_buffer = nullptr;
    const bool indirect = indirect_args != 0 || host_indirect.active();
    if (host_indirect.active()) {
        indirect_buffer = host_indirect.args;
        indirect_offset = host_indirect.offset;
    } else if (indirect_args != 0) {
        indirect_buffer = resolve_indirect_args(
            indirect_args, indirect_offset,
            indexed ? "DrawIndexedInstancedIndirect" : "DrawInstancedIndirect",
            // D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS: 5 UINTs;
            // D3D11_DRAW_INSTANCED_INDIRECT_ARGS: 4.
            (indexed ? 5u : 4u) * static_cast<u32>(sizeof(u32)));
        if (indirect_buffer == nullptr) return;
    } else if ((variant == nullptr ||
                (variant->kind != DrawVariant::Kind::GeometryOutput &&
                 variant->kind != DrawVariant::Kind::MeshGeometry &&
                 variant->kind != DrawVariant::Kind::Tessellated)) &&
               (count == 0 || instance_count == 0)) {
        // Pass C of the geometry emulation carries its count in the variant
        // (the whole expansion region), not in `count`.
        pipeline_diag("Draw skipped: zero vertex/instance count");
        static const bool zero_stats = d3d11_skip_stats_enabled();
        if (zero_stats) {
            draw_note_zero_count(state_it->second, indexed, count,
                                 instance_count);
        }
        return;
    }
    auto& state = state_it->second;
    if (indirect_args != 0 && variant == nullptr &&
        indirect_check_collecting()) [[unlikely]] {
        indirect_check_note_draw(context, state, indexed, indirect_args,
                                 indirect_offset);
    }
    // ---- state census (VITREO_D3D11_STATE_CENSUS=1, DIAGNOSTIC).
    if (d3d11_census::enabled && variant == nullptr) [[unlikely]] {
        census_guest_draw(context, state, indexed, indirect);
    }
    // ---- end state census
    // PIPELINE_STATISTICS counts the guest's draw once, before any emulation
    // pass (capture, geometry expansion, patch draw) re-enters here. A draw
    // that reaches the rasterizer directly also captures its vertex
    // shader's outputs for the clipper counts; a draw that then never
    // reaches the backend leaves them uncounted, which the query reports.
    StatisticsDraw statistics{};
    if (variant == nullptr) {
        count_pipeline_draw(context, indexed, count, start_location,
                            base_vertex, instance_count, indirect_buffer,
                            indirect_offset, statistics);
    }
    struct StatisticsGuard {
        D3D11Manager* self;
        GuestAddr context;
        StatisticsDraw& plan;
        ~StatisticsGuard() {
            if (!plan.active) return;
            self->mark_statistics_unmeasured(
                context, 1u << ::vitreo::graphics::STAT_C_PRIMITIVES,
                "CPrimitives of a draw that did not reach the backend");
        }
    } statistics_guard{this, context, statistics};

    const bool is_capture =
        variant != nullptr && variant->kind == DrawVariant::Kind::Capture;
    // The mesh draw of a geometry program is a geometry-output draw in every
    // respect but its pipeline (object+mesh) and its geometry-stage bindings.
    const bool is_mesh_geometry =
        variant != nullptr && variant->kind == DrawVariant::Kind::MeshGeometry;
    // A capture in the guest's own pass keeps the pass exactly as the guest's
    // draws describe it (targets, formats, samples, occlusion), so it and the
    // mesh draw after it share their encoder; only the 1x1 capture replaces
    // the output merger.
    const bool capture_offscreen = is_capture && !variant->capture_in_pass;
    const bool is_geometry_output =
        variant != nullptr &&
        (variant->kind == DrawVariant::Kind::GeometryOutput ||
         is_mesh_geometry);
    const bool is_tessellated =
        variant != nullptr && variant->kind == DrawVariant::Kind::Tessellated;
    // Pass C drawing lines as the rectangles D3D rasterizes
    // (execute_line_quads, geometry_expand).
    const bool line_quad_pass =
        is_geometry_output && variant->line_quad_divisor != 0;

    // A bound geometry shader changes what a draw is. A geometry PROGRAM runs
    // as capture -> compute expansion -> draw of the expansion (11.16). A
    // stream-output one streams the draw first (capture + repack) and then
    // rasterizes as an ordinary draw only if its rasterized stream is 0.
    // Both re-enter this function with a DrawVariant for their own draws.
    // Hull and domain stages (11.17) run as capture -> hull kernel -> patch
    // draw. A patch-list topology with no tessellation stages is an invalid
    // draw, and so is either stage without the other: nothing is drawn.
    if (variant == nullptr && !draw_emulated_stages_servable(state)) return;
    if (variant == nullptr &&
        (state.hull_shader != 0 || state.domain_shader != 0 ||
         (state.primitive_topology >= 33 && state.primitive_topology <= 64))) {
        if (state.hull_shader != 0 || state.domain_shader != 0) {
            execute_tessellation(context, indexed, count, start_location,
                                 base_vertex, instance_count, first_instance,
                                 IndirectDraw{indirect_buffer,
                                              indirect_offset});
        } else {
            pipeline_diag("Draw skipped: a patch-list topology needs hull and "
                          "domain shaders");
        }
        return;
    }
    if (variant == nullptr && state.geometry_shader != 0) {
        const auto gs = m_geometry_shaders.find_live(state.geometry_shader);
        if (gs != nullptr && gs->program) {
            execute_geometry(context, indexed, count, start_location,
                             base_vertex, instance_count, first_instance,
                             IndirectDraw{indirect_buffer, indirect_offset});
            return;
        }
        if (!execute_stream_out(context, indexed, count, start_location,
                                base_vertex, instance_count, first_instance,
                                IndirectDraw{indirect_buffer,
                                             indirect_offset})) {
            return;
        }
    }

    // Lines -- or triangles in WIREFRAME fill -- in the quadrilateral or
    // alpha-antialiased mode are drawn as the rectangles D3D rasterizes
    // (execute_line_quads). What it cannot serve (an indirect draw, or one
    // it declines) is drawn aliased, reported below.
    if (variant == nullptr && !indirect &&
        line_rasterization_mode(state) != 0) {
        bool wireframe = false;
        if (const auto rs = m_rasterizer_states.find_live(state.rasterizer_state);
            state.rasterizer_state != 0 && rs != nullptr) {
            wireframe = rs->desc.fill_mode == 2u;
        }
        const u32 topology = state.primitive_topology;
        const bool lines = topology == 2 || topology == 3 || topology == 10 ||
                           topology == 11;
        const bool triangles =
            wireframe && (topology == 4 || topology == 5 || topology == 12 ||
                          topology == 13);
        if ((lines || triangles) &&
            execute_line_quads(context, indexed, count, start_location,
                               base_vertex, instance_count, first_instance,
                               line_rasterization_mode(state))) {
            return;
        }
    }
    auto vs = m_vertex_shaders.find_live(state.vertex_shader);
    auto ps = m_pixel_shaders.find_live(state.pixel_shader);
    // The capture draw runs the vertex stage only.
    const bool pixel_shader_disabled =
        state.pixel_shader == 0 || is_capture;
    if (vs == nullptr || vs->msl_source.empty() ||
        (!pixel_shader_disabled &&
         (ps == nullptr || ps->msl_source.empty()))) {
        pipeline_diag("Draw skipped: required shader MSL missing");
        return;
    }

    DrawExec d{context, indexed, count, start_location, base_vertex,
               instance_count, first_instance, indirect_args, indirect_offset,
               variant, guest_draw, scratch, translating, state,
               indirect_buffer, indirect, statistics, is_capture,
               is_mesh_geometry, capture_offscreen, is_geometry_output,
               is_tessellated, line_quad_pass, vs, ps, pixel_shader_disabled};
    draw_resolve_attachments(d);
    if (!draw_output_merger_plan(d)) return;
    if (!draw_fragment_source(d)) return;
    if (!draw_target_extents(d)) return;
    if (!draw_input_assembly(d)) return;
    draw_blend_state(d);
    if (!draw_find_pipeline(d)) return;

    DrawEmit e{d};
    draw_push_constants(e);
    if (!draw_vertex_streams(e)) return;
    if (!draw_assemble_indices(e)) return;
    if (!draw_pad_vertex_streams(e)) return;
    if (!draw_stage_buffers(e)) return;
    if (!draw_stage_resources(e)) return;
    if (!draw_diagnostics(e)) return;
    draw_raster_state(e);
    if (!draw_depth_stencil_state(e)) return;
    if (!draw_variant_overrides(e)) return;
    draw_submit(e);
}

} // namespace vitreo::winapi::d3d11
