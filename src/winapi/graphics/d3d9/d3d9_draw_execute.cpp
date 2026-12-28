// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_draw_execute.cpp
/// @brief D3D9 worker-side draw execution: turns a recorded draw snapshot
///        into a shared-core `BackendDrawCall`.
///
/// The uniform layouts packed here must match the generated fixed-function
/// and SM3 shaders; see `D3D9Manager::pack_vertex_uniforms`.

#include "winapi/graphics/d3d9/d3d9_draw_internal.hpp"
#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"
#include "winapi/graphics/d3d9/d3d9_cs.hpp"

#include "graphics/shaders/ff_emulation.hpp"
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vitreo::winapi::inline d3d9 {

using namespace d3d9_draw_detail;

namespace {

/// Bytes a vertex element occupies, for bounds-checking a declaration against
/// the stride the app bound. Mirrors D3DDECLTYPE sizes.
[[nodiscard]] u32 d3d9_vertex_format_size(::vitreo::graphics::BackendVertexFormat f) {
    using F = ::vitreo::graphics::BackendVertexFormat;
    switch (f) {
    case F::Float1: return 4;
    case F::Float2: return 8;
    case F::Float3: return 12;
    case F::Float4: return 16;
    case F::UByte4NormalizedBGRA:
    case F::UByte4Normalized:
    case F::UByte4: return 4;
    case F::Short2:
    case F::Short2Normalized:
    case F::UShort2Normalized:
    case F::Half2: return 4;
    case F::Short4:
    case F::Short4Normalized:
    case F::UShort4Normalized:
    case F::Half4: return 8;
    case F::Dec3N: return 4;
    }
    return 16;
}

[[nodiscard]] ::vitreo::graphics::BackendBlendFactor blend_factor(u32 d3d_factor) {
    switch (d3d_factor) {
    case 1:  return ::vitreo::graphics::BackendBlendFactor::Zero;
    case 2:  return ::vitreo::graphics::BackendBlendFactor::One;
    case 3:  return ::vitreo::graphics::BackendBlendFactor::SourceColor;
    case 4:  return ::vitreo::graphics::BackendBlendFactor::OneMinusSourceColor;
    case 5:  return ::vitreo::graphics::BackendBlendFactor::SourceAlpha;
    case 6:  return ::vitreo::graphics::BackendBlendFactor::OneMinusSourceAlpha;
    case 7:  return ::vitreo::graphics::BackendBlendFactor::DestinationAlpha;
    case 8:  return ::vitreo::graphics::BackendBlendFactor::OneMinusDestinationAlpha;
    case 9:  return ::vitreo::graphics::BackendBlendFactor::DestinationColor;
    case 10: return ::vitreo::graphics::BackendBlendFactor::OneMinusDestinationColor;
    case 11: return ::vitreo::graphics::BackendBlendFactor::SourceAlphaSaturated;
    case 14: return ::vitreo::graphics::BackendBlendFactor::BlendColor;
    case 15: return ::vitreo::graphics::BackendBlendFactor::OneMinusBlendColor;
    default: return ::vitreo::graphics::BackendBlendFactor::One;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendBlendOperation blend_operation(u32 d3d_op) {
    switch (d3d_op) {
    case 2: return ::vitreo::graphics::BackendBlendOperation::Subtract;
    case 3: return ::vitreo::graphics::BackendBlendOperation::ReverseSubtract;
    case 4: return ::vitreo::graphics::BackendBlendOperation::Min;
    case 5: return ::vitreo::graphics::BackendBlendOperation::Max;
    default: return ::vitreo::graphics::BackendBlendOperation::Add;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendCompare compare_function(u32 d3d_compare) {
    switch (d3d_compare) {
    case 1: return ::vitreo::graphics::BackendCompare::Never;
    case 2: return ::vitreo::graphics::BackendCompare::Less;
    case 3: return ::vitreo::graphics::BackendCompare::Equal;
    case 4: return ::vitreo::graphics::BackendCompare::LessEqual;
    case 5: return ::vitreo::graphics::BackendCompare::Greater;
    case 6: return ::vitreo::graphics::BackendCompare::NotEqual;
    case 7: return ::vitreo::graphics::BackendCompare::GreaterEqual;
    default: return ::vitreo::graphics::BackendCompare::Always;
    }
}

/// D3DSTENCILOP (d3d9types.h).
[[nodiscard]] ::vitreo::graphics::BackendStencilOperation stencil_operation(u32 d3d_op) {
    using Op = ::vitreo::graphics::BackendStencilOperation;
    switch (d3d_op) {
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

[[nodiscard]] ::vitreo::graphics::BackendAddressMode address_mode(u32 d3d_address) {
    switch (d3d_address) {
    case 1: return ::vitreo::graphics::BackendAddressMode::Wrap;
    case 2: return ::vitreo::graphics::BackendAddressMode::Mirror;
    case 3: return ::vitreo::graphics::BackendAddressMode::Clamp;
    case 4: return ::vitreo::graphics::BackendAddressMode::Border;
    case 5: return ::vitreo::graphics::BackendAddressMode::MirrorOnce;
    default: return ::vitreo::graphics::BackendAddressMode::Wrap;
    }
}

/// D3DTEXF_POINT is 1, D3DTEXF_LINEAR is 2; anything higher is an anisotropic
/// or gaussian variant that still resolves to linear sampling here.
[[nodiscard]] ::vitreo::graphics::BackendFilter texture_filter(u32 d3d_filter) {
    return d3d_filter >= 2 ? ::vitreo::graphics::BackendFilter::Linear
                           : ::vitreo::graphics::BackendFilter::Nearest;
}

/// Learn, D3DSAMPLERSTATETYPE / D3DTEXTUREFILTERTYPE: D3DSAMP_MAXANISOTROPY is
/// the limit of D3DTEXF_ANISOTROPIC and means nothing to the other filters.
/// Metal has one limit and applies it whenever it is above 1, so the sampler
/// gets it only with an anisotropic minification filter. An anisotropic
/// magnification filter needs nothing: a magnified footprint is below one
/// texel on both axes, where bilinear is the same filter.
[[nodiscard]] u32 max_anisotropy(u32 min_filter, u32 limit) {
    constexpr u32 D3DTEXF_ANISOTROPIC = 3;
    return min_filter == D3DTEXF_ANISOTROPIC ? std::clamp(limit, 1u, 16u) : 1u;
}

/// A translated pixel shader for a draw without a depth-stencil surface.
/// Direct3D 9 draws with whatever shader is set (Learn,
/// SetDepthStencilSurface: null disables the depth-stencil operation), so an
/// oDepth value just has nowhere to go; Metal refuses a pipeline whose
/// fragment shader has a depth output and no attachment to take it.
[[nodiscard]] std::string without_depth_output(std::string msl) {
    constexpr std::string_view kMember = "    float depth [[depth(any)]];\n";
    constexpr std::string_view kOutput = "    Sm3FragmentOut out;\n";
    constexpr std::string_view kWritten = "out.depth";
    constexpr std::string_view kUnused = "unused_depth";
    const usize member = msl.find(kMember);
    if (member == std::string::npos) return msl;
    msl.erase(member, kMember.size());
    const usize output = msl.find(kOutput);
    if (output == std::string::npos) return msl;
    msl.insert(output + kOutput.size(), "    float unused_depth = 0.0;\n");
    for (usize at = msl.find(kWritten); at != std::string::npos;
         at = msl.find(kWritten, at + kUnused.size())) {
        msl.replace(at, kWritten.size(), kUnused);
    }
    return msl;
}

[[nodiscard]] constexpr bool d3d9_draws_triangles(u32 primitive_type) noexcept {
    return primitive_type != D3DPT_POINTLIST && primitive_type != D3DPT_LINELIST &&
           primitive_type != D3DPT_LINESTRIP;
}

/// Values execute_recorded_draw derives from one draw snapshot and hands to
/// each of its phases.
struct RecordedDrawState {
    bool programmable_vs{false};
    bool programmable_ps{false};
    bool programmable_pair{false};
    const ::vitreo::graphics::Sm3Shader* vertex_shader{nullptr};
    const ::vitreo::graphics::Sm3Shader* pixel_shader{nullptr};

    bool flat_shading{false};
    bool point_size_output{false};
    u32 clip_plane_mask{0};
    bool clip_planes_enabled{false};
    float point_minimum{0.0f};
    float point_maximum{0.0f};
    float point_size{0.0f};
    bool use_vertex_fog_factor{false};
    std::array<float, ::vitreo::graphics::SM3_MAX_SAMPLERS> pixel_lod_biases{};
    std::array<float, ::vitreo::graphics::SM3_MAX_SAMPLERS> vertex_lod_biases{};
    /// A sampler the stage's shader reads has a bias: the shader adds the
    /// stage's biases, which its uniforms carry.
    bool pixel_lod_bias{false};
    bool vertex_lod_bias{false};
    /// D3DRS_DEPTHBIAS in post-projection z; 0 for points and lines.
    float depth_bias{0.0f};

    bool blend_enabled{false};
    u32 source_blend{0};
    u32 destination_blend{0};
    u32 color_blend_op{0};
    bool separate_alpha_blend{false};
    u32 source_blend_alpha{0};
    u32 destination_blend_alpha{0};
    u32 alpha_blend_op{0};
    std::array<u32, 4> color_writes{};
    bool has_depth{false};

    /// What the pixel shader's samplers s8..s15 read, when it has any.
    std::optional<::vitreo::graphics::BackendUpperFragmentTextures> upper_textures;

    std::array<bool, D3D9_MAX_STREAMS> vertex_buffer_per_instance{};
    std::array<unsigned, D3D9_MAX_STREAMS> vertex_buffer_step_rates{};
    unsigned instance_count{1};

    u64 pipeline_key{0};
    unsigned raster_samples{1};
    bool ps_alpha_test{false};
    u32 ps_alpha_func{0};
    u32 ps_alpha_ref{0};
    u32 ps_srgb_texture_mask{0};
    /// d3d9_depth_compare_mask of the stages the pixel pipeline reads.
    u32 depth_compare_mask{0};
    bool ps_srgb_write{false};
    bool ps_vertex_fog{false};
    bool ps_table_fog{false};
    std::array<u32, 8> sm1_stage_ttf{};
    std::array<u8, 8> sm1_stage_dims{};
    bool sm1_projected{false};
    bool sm1_non_2d{false};
};

/// Vertex attributes for the bound declaration: a programmable VS matches
/// each declared input to an element; otherwise elements are numbered in
/// order. False when the VS declares an input the layout lacks.
[[gnu::always_inline]] bool collect_draw_vertex_attributes(
    D3d9DrawSnapshot& snap, bool programmable_vs,
    const ::vitreo::graphics::Sm3Shader* vertex_shader,
    std::vector<::vitreo::graphics::BackendVertexAttribute>& attributes) {
    if (programmable_vs) {
        for (const ::vitreo::graphics::Sm3InputElement& input : vertex_shader->inputs) {
            const u32 usage = static_cast<u32>(input.usage);
            const D3D9Manager::FvfElement* match = nullptr;
            for (const D3D9Manager::FvfElement& element : snap.elements) {
                if (element.usage == usage &&
                    element.usage_index == input.usage_index) {
                    match = &element;
                    break;
                }
            }
            if (match == nullptr) {
                VITREO_TRACE("[d3d9] Draw: the vertex shader declares usage "
                             "%u index %u, which the bound vertex layout does "
                             "not provide\n",
                             usage, input.usage_index);
                return false;
            }
            attributes.push_back({input.register_index, match->offset,
                                  match->format, match->stream});
        }
    } else {
        unsigned location = 0;
        for (const D3D9Manager::FvfElement& element : snap.elements) {
            attributes.push_back({location++, element.offset, element.format,
                                  element.stream});
        }
    }
    return true;
}

/// A declaration drawn through fixed function: synthesize its FVF flags and,
/// for a generated FF vertex shader, rebuild the attributes at canonical
/// locations. False when a required semantic is missing.
[[gnu::always_inline]] bool rebuild_declaration_ff_layout(
    D3d9DrawSnapshot& snap, bool programmable_vs, ::vitreo::graphics::FFPipelineState& ff,
    std::vector<::vitreo::graphics::BackendVertexAttribute>& attributes) {
    u32 synthesized = 0;
    u32 tex_count = 0;
    for (const D3D9Manager::FvfElement& element : snap.elements) {
        if (element.usage == 0 && element.usage_index == 0) {
            synthesized |= 0x002;
        } else if (element.usage == 9) {
            synthesized |= 0x004;
        } else if (element.usage == 3) {
            synthesized |= 0x010;
        } else if (element.usage == 4) {
            synthesized |= 0x020;
        } else if (element.usage == 10) {
            synthesized |= (element.usage_index == 0) ? 0x040u : 0x080u;
        } else if (element.usage == 5) {
            tex_count = std::max(tex_count, element.usage_index + 1);
        }
    }
    if ((synthesized & 0x006) == 0) {
        synthesized |= 0x002;
    }
    synthesized |= (tex_count & 0xF) << 8;
    ff.fvf_flags = synthesized;

    // A programmable VS binds declaration elements to the dcl vn
    // register (Learn: Input Register). Those attribute indices must
    // stay on the Metal descriptor. Sequential rebuild is only for
    // generated FF vertex shaders.
    if (!programmable_vs) {
        // Fixed-function declaration shaders use canonical attribute
        // locations, but declaration elements may appear in any order.
        // Preserve usage indices explicitly so POSITION1/NORMAL1 cannot
        // alias their index-0 counterparts during D3DVBF_TWEENING.
        attributes.clear();
        u32 location = 0;
        const auto append_semantic = [&](u32 usage, u32 usage_index) {
            const D3D9Manager::FvfElement* element =
                find_fvf_element(snap.elements, usage, usage_index);
            if (element == nullptr) return false;
            attributes.push_back({location++, element->offset,
                                  element->format, element->stream});
            return true;
        };
        // Learn D3DDECLUSAGE_POSITIONT: transformed screen-space
        // position. The FF rebuild used to require POSITION0 and
        // silently drop the draw when the declaration only had
        // POSITIONT -- typical 2D UI quads never reached the RT.
        if ((synthesized & D3DFVF_XYZRHW) != 0) {
            if (!append_semantic(9, 0)) return false;
        } else if (!append_semantic(0, 0)) {
            return false;
        }
        if ((synthesized & D3DFVF_XYZRHW) == 0 && ff.vertex_tweening &&
            !append_semantic(0, 1)) {
            return false;
        }
        if ((synthesized & D3DFVF_NORMAL) != 0) {
            if (!append_semantic(3, 0)) return false;
            if (ff.vertex_tweening && !append_semantic(3, 1)) return false;
        }
        if ((synthesized & D3DFVF_PSIZE) != 0 &&
            !append_semantic(4, 0)) return false;
        if ((synthesized & D3DFVF_DIFFUSE) != 0 &&
            !append_semantic(10, 0)) return false;
        if ((synthesized & D3DFVF_SPECULAR) != 0 &&
            !append_semantic(10, 1)) return false;
        for (u32 i = 0; i < tex_count; ++i) {
            if (!append_semantic(5, i)) return false;
        }
    }
    return true;
}

/// Blend, colour-write and depth-attachment state of the draw.
template <typename RenderStateFn>
[[gnu::always_inline]] void read_recorded_blend_state(D3d9DrawSnapshot& snap, RecordedDrawState& st,
                               const RenderStateFn& render_state) {
    st.blend_enabled = render_state(D3DRS_ALPHABLENDENABLE) != 0;
    const u32 source_blend_state = render_state(D3DRS_SRCBLEND);
    const u32 destination_blend_state = render_state(D3DRS_DESTBLEND);
    // D3DBLEND_BOTHSRCALPHA and BOTHINVSRCALPHA are legacy source-state
    // shorthands which also override D3DRS_DESTBLEND.  Canonicalize them
    // before creating the backend pipeline so the paired Windows contract is
    // preserved without teaching the shared backend D3D9-only values.
    u32 source_blend = source_blend_state;
    u32 destination_blend = destination_blend_state;
    if (source_blend_state == 12u) { // D3DBLEND_BOTHSRCALPHA
        source_blend = 5u;           // D3DBLEND_SRCALPHA
        destination_blend = 6u;      // D3DBLEND_INVSRCALPHA
    } else if (source_blend_state == 13u) { // D3DBLEND_BOTHINVSRCALPHA
        source_blend = 6u;                 // D3DBLEND_INVSRCALPHA
        destination_blend = 5u;            // D3DBLEND_SRCALPHA
    }
    st.source_blend = source_blend;
    st.destination_blend = destination_blend;
    st.color_blend_op = render_state(D3DRS_BLENDOP);
    st.separate_alpha_blend =
        render_state(D3DRS_SEPARATEALPHABLENDENABLE) != 0;
    st.source_blend_alpha = st.separate_alpha_blend
                                ? render_state(D3DRS_SRCBLENDALPHA)
                                : st.source_blend;
    st.destination_blend_alpha =
        st.separate_alpha_blend ? render_state(D3DRS_DESTBLENDALPHA)
                                : st.destination_blend;
    st.alpha_blend_op = st.separate_alpha_blend
                            ? render_state(D3DRS_BLENDOPALPHA)
                            : st.color_blend_op;
    st.color_writes = std::array<u32, 4>{
        render_state(D3DRS_COLORWRITEENABLE),
        render_state(D3DRS_COLORWRITEENABLE1),
        render_state(D3DRS_COLORWRITEENABLE2),
        render_state(D3DRS_COLORWRITEENABLE3)};
    st.has_depth = snap.to_back_buffer
                       ? snap.depth_stencil_surface != 0
                       : snap.rt_depth != nullptr;
}

/// A stream bound with stride 0: every vertex reads the same data.
[[nodiscard]] bool constant_stream(const D3d9DrawSnapshot& snap, u32 slot) noexcept {
    return snap.stream_used[slot] && snap.streams[slot].stride == 0;
}

/// VITREO_D3D9_LAYOUT_LOG: one line per distinct (vertex shader, layout).
void log_recorded_draw_layout(D3d9DrawSnapshot& snap) {
    static std::set<u64> logged;
    u64 key = (static_cast<u64>(snap.vertex_shader) << 32) ^ snap.fvf;
    for (const auto& element : snap.elements) {
        key = key * 1099511628211ull ^
              ((static_cast<u64>(element.stream) << 40) |
               (static_cast<u64>(element.usage) << 32) |
               (static_cast<u64>(element.usage_index) << 24) |
               (static_cast<u64>(element.format) << 16) | element.offset);
        key = key * 1099511628211ull ^
              ((static_cast<u64>(snap.streams[element.stream % D3D9_MAX_STREAMS].stride) << 32) |
               snap.streams[element.stream % D3D9_MAX_STREAMS].frequency);
    }
    if (logged.insert(key).second) {
        std::fprintf(stderr, "[layout] vs=0x%08x ps=0x%08x fvf=0x%x indexed=%u prims=%u:",
                     snap.vertex_shader, snap.pixel_shader, snap.fvf,
                     snap.indexed ? 1u : 0u, snap.element_count);
        for (const auto& element : snap.elements) {
            const auto& stream = snap.streams[element.stream % D3D9_MAX_STREAMS];
            std::fprintf(stderr, " [s%u u%u/%u fmt%u off%u stride%u freq0x%x]",
                         element.stream, element.usage, element.usage_index,
                         static_cast<unsigned>(element.format), element.offset,
                         stream.stride, stream.frequency);
        }
        std::fprintf(stderr, "\n");
    }
}

/// VITREO_D3D9_DECL_AUDIT: each distinct element that cannot be fetched
/// legally from the stream it names, reported once.
void audit_recorded_draw_declaration(D3d9DrawSnapshot& snap, u64 shader_hash) {
    static std::set<u64> seen;
    for (const auto& element : snap.elements) {
        const u32 slot = element.stream;
        if (slot >= D3D9_MAX_STREAMS) continue;
        const auto& stream = snap.streams[slot];
        const u32 size = d3d9_vertex_format_size(element.format);
        const char* problem = nullptr;
        if (stream.buffer == 0) {
            problem = "element names an unbound stream";
        } else if (stream.stride != 0 &&
                   element.offset + size > stream.stride) {
            problem = "element runs past the vertex stride";
        }
        if (problem == nullptr) continue;
        const u64 key = (static_cast<u64>(shader_hash) << 24) ^
                        (static_cast<u64>(element.usage) << 16) ^
                        (static_cast<u64>(element.usage_index) << 12) ^
                        (static_cast<u64>(element.offset) << 4) ^ slot;
        if (!seen.insert(key).second) continue;
        std::fprintf(stderr,
                     "[decl-audit] %s: vs=0x%llx stream=%u usage=%u/%u "
                     "offset=%u size=%u stride=%u\n",
                     problem,
                     static_cast<unsigned long long>(shader_hash), slot,
                     element.usage, element.usage_index, element.offset,
                     size, stream.stride);
    }
}

/// Per-stream instancing (D3DSTREAMSOURCE_INSTANCEDATA step rates) and the
/// instance count stream 0 carries for an indexed draw.
[[gnu::always_inline]] void compute_recorded_stream_instancing(D3d9DrawSnapshot& snap,
                                        RecordedDrawState& st) {
    constexpr u32 kStreamFreqMask =
        ~(D3DSTREAMSOURCE_INDEXEDDATA | D3DSTREAMSOURCE_INSTANCEDATA);
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        const u32 frequency = snap.streams[slot].frequency;
        if ((frequency & D3DSTREAMSOURCE_INSTANCEDATA) != 0) {
            st.vertex_buffer_per_instance[slot] = true;
            st.vertex_buffer_step_rates[slot] =
                std::max(1u, frequency & kStreamFreqMask);
        }
    }
    if (snap.indexed) {
        const u32 frequency0 = snap.streams[0].frequency;
        if ((frequency0 & D3DSTREAMSOURCE_INDEXEDDATA) != 0) {
            const u32 count = frequency0 & kStreamFreqMask;
            if (count != 0) {
                st.instance_count = count;
            }
        }
    }
}

/// The pipeline cache key: every state the specialized shaders and the
/// pipeline descriptor depend on, plus the ps_1_x per-stage specialization.
template <typename RenderStateFn, typename StateValueFn>
[[gnu::always_inline]] void mix_recorded_pipeline_key(
    D3d9DrawSnapshot& snap, ::vitreo::graphics::FFPipelineState& ff,
    std::vector<::vitreo::graphics::BackendVertexAttribute>& attributes, u64 shader_hash,
    RecordedDrawState& st, const RenderStateFn& render_state,
    const StateValueFn& state_value) {
    const bool programmable_vs = st.programmable_vs;
    const bool programmable_ps = st.programmable_ps;
    const bool programmable_pair = st.programmable_pair;
    const ::vitreo::graphics::Sm3Shader* vertex_shader = st.vertex_shader;
    const ::vitreo::graphics::Sm3Shader* pixel_shader = st.pixel_shader;

    u64& pipeline_key = st.pipeline_key;
    pipeline_key = shader_hash;
    const auto mix = [&pipeline_key](u64 value) {
        pipeline_key ^= value + 0x9E3779B97F4A7C15ULL + (pipeline_key << 6) +
                        (pipeline_key >> 2);
    };
    mix(st.blend_enabled ? 1u : 0u);
    mix(st.source_blend);
    mix(st.destination_blend);
    mix(st.color_blend_op);
    mix(st.separate_alpha_blend ? 1u : 0u);
    mix(st.source_blend_alpha);
    mix(st.destination_blend_alpha);
    mix(st.alpha_blend_op);
    for (const u32 color_write : st.color_writes) {
        mix(color_write);
    }
    mix(snap.color_format);
    for (u32 slot = 1; slot < snap.color_formats.size(); ++slot) {
        mix(snap.color_formats[slot]);
    }
    mix(st.has_depth ? 1u : 0u);
    mix(snap.rt_depth != nullptr ? static_cast<u64>(snap.rt_depth->desc().pixel_format) : 0u);
    st.raster_samples = [&]() -> unsigned {
        if (snap.to_back_buffer) {
            return d3d9_raster_sample_count(snap.multi_sample_type,
                                            snap.multi_sample_quality,
                                            snap.backend);
        }
        if (snap.rt_color != nullptr && snap.rt_color->desc().sample_count > 1) {
            return snap.rt_color->desc().sample_count;
        }
        return 1;
    }();
    mix(st.raster_samples);
    st.ps_alpha_test =
        programmable_ps && render_state(D3DRS_ALPHATESTENABLE) != 0;
    st.ps_alpha_func = render_state(D3DRS_ALPHAFUNC);
    st.ps_alpha_ref = render_state(D3DRS_ALPHAREF);
    if (st.ps_alpha_test) {
        mix(1u);
        mix(st.ps_alpha_func);
    }
    // sRGB conversion for a programmable pixel shader: the sampler-state read
    // decode and the render-state write encode both fold into the translated
    // shader, the same way alpha test and fog do.
    // Read the two states from the snapshot rather than from `ff`: a fully
    // programmable vs+ps pair never builds the fixed-function state at all.
    st.ps_srgb_texture_mask =
        programmable_ps ? d3d9_srgb_texture_mask(*snap.tables) : 0u;
    st.ps_srgb_write =
        programmable_ps && state_value(D3DRS_SRGBWRITEENABLE) != 0;
    if (st.ps_srgb_texture_mask != 0) {
        mix(7u);
        mix(st.ps_srgb_texture_mask);
    }
    if (st.ps_srgb_write) {
        mix(8u);
    }
    if (programmable_ps) {
        u32 used = 0;
        for (u32 slot = 0; slot < pixel_shader->samplers_used.size(); ++slot) {
            if (pixel_shader->samplers_used[slot]) used |= 1u << slot;
        }
        st.depth_compare_mask = d3d9_depth_compare_mask(snap, used);
    } else {
        st.depth_compare_mask = ff.depth_compare_mask;
    }
    if (st.depth_compare_mask != 0) {
        mix(11u);
        mix(st.depth_compare_mask);
    }
    st.ps_vertex_fog =
        programmable_ps && programmable_vs &&
        render_state(D3DRS_FOGENABLE) != 0 &&
        render_state(D3DRS_FOGTABLEMODE) == 0 && vertex_shader->writes_fog;
    st.ps_table_fog =
        programmable_ps && render_state(D3DRS_FOGENABLE) != 0 &&
        render_state(D3DRS_FOGTABLEMODE) != 0;
    if (st.ps_vertex_fog) {
        mix(2u);
    }
    if (st.ps_table_fog) {
        mix(6u);
        mix(render_state(D3DRS_FOGTABLEMODE));
        mix(ff.table_fog_w ? 1u : 0u);
    }
    if (programmable_pair && st.flat_shading) {
        mix(3u);
    }
    if (programmable_pair && st.point_size_output) {
        mix(4u);
    }
    if (programmable_vs && st.clip_planes_enabled) {
        mix(5u);
    }
    const auto any_lod_bias = [](const ::vitreo::graphics::Sm3Shader& shader,
                                 const auto& biases) {
        for (u32 slot = 0; slot < biases.size(); ++slot) {
            if (shader.samplers_used[slot] && biases[slot] != 0.0f) return true;
        }
        return false;
    };
    st.pixel_lod_bias =
        programmable_ps && any_lod_bias(*pixel_shader, st.pixel_lod_biases);
    st.vertex_lod_bias =
        programmable_vs && any_lod_bias(*vertex_shader, st.vertex_lod_biases);
    if (st.pixel_lod_bias) {
        mix(9u);
    }
    if (st.vertex_lod_bias) {
        mix(10u);
    }
    if (st.depth_bias != 0.0f) {
        mix(12u);
    }
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        mix(snap.stream_layout_strides[slot]);
        mix(constant_stream(snap, slot) ? 1u : 0u);
        mix(st.vertex_buffer_per_instance[slot] ? 1u : 0u);
        mix(st.vertex_buffer_step_rates[slot]);
    }
    for (const ::vitreo::graphics::BackendVertexAttribute& attr : attributes) {
        mix(attr.shader_location);
        mix(attr.offset);
        mix(static_cast<u64>(attr.format));
        mix(attr.buffer_index);
    }

    st.sm1_stage_ttf = std::array<u32, 8>{};
    // ps_1_x samples each stage in the dimension of the texture bound there
    // (D3DSTT_2D 2, CUBE 3, VOLUME 4); the create-time translation assumed 2D.
    st.sm1_stage_dims = std::array<u8, 8>{};
    st.sm1_stage_dims.fill(2);
    st.sm1_projected = false;
    st.sm1_non_2d = false;
    if (programmable_ps && pixel_shader->major == 1) {
        for (u32 stage = 0; stage < st.sm1_stage_dims.size(); ++stage) {
            const D3d9DrawSnapshot::TextureSnap& bound = snap.textures[stage];
            if (bound.tex3d != nullptr) {
                st.sm1_stage_dims[stage] = 4;
            } else if (bound.tex2d != nullptr && bound.tex2d->desc().cube) {
                st.sm1_stage_dims[stage] = 3;
            }
            st.sm1_non_2d |= st.sm1_stage_dims[stage] != 2;
            mix(st.sm1_stage_dims[stage]);
        }
        for (u32 stage = 0; stage < st.sm1_stage_ttf.size(); ++stage) {
            const u32* const found = snap.tables->stage_states[stage].find(
                D3DTSS_TEXTURETRANSFORMFLAGS);
            st.sm1_stage_ttf[stage] =
                found != nullptr
                    ? *found
                    : d3d9_default_texture_stage_state(
                          stage, D3DTSS_TEXTURETRANSFORMFLAGS);
            mix(st.sm1_stage_ttf[stage]);
            if ((st.sm1_stage_ttf[stage] & 0x100u) != 0) {
                st.sm1_projected = true;
            }
        }
    }
}

/// Pipeline-cache miss: specialize the shaders, build the descriptor, create
/// the backend pipeline and store it under the key. Null when any step fails.
template <typename RenderStateFn>
::vitreo::graphics::BackendPipeline* create_recorded_draw_pipeline(
    D3d9DrawSnapshot& snap, ::vitreo::graphics::FFPipelineState& ff,
    std::vector<::vitreo::graphics::BackendVertexAttribute>& attributes,
    RecordedDrawState& st, D3d9SubmitQueue& queue,
    const RenderStateFn& render_state) {
    const bool programmable_vs = st.programmable_vs;
    const bool programmable_ps = st.programmable_ps;
    const bool programmable_pair = st.programmable_pair;
    const ::vitreo::graphics::Sm3Shader* vertex_shader = st.vertex_shader;
    const ::vitreo::graphics::Sm3Shader* pixel_shader = st.pixel_shader;
    const u64 pipeline_key = st.pipeline_key;

    ::vitreo::graphics::BackendPipelineDesc desc{};
    const auto specialized_vs_msl = [&]() -> std::string {
        std::string msl = vertex_shader->msl;
        if (st.vertex_lod_bias) {
            msl = ::vitreo::graphics::apply_sm3_sampler_lod_bias(std::move(msl));
        }
        if (st.flat_shading) {
            msl = ::vitreo::graphics::apply_sm3_flat_shading(std::move(msl));
        }
        if (st.point_size_output) {
            msl = ::vitreo::graphics::apply_sm3_point_size(
                std::move(msl), vertex_shader->writes_point_size);
        }
        if (st.clip_planes_enabled) {
            msl = ::vitreo::graphics::apply_sm3_clip_planes(std::move(msl));
        }
        return msl;
    };
    auto specialized_ps_msl = [&]() -> std::string {
        std::string msl = pixel_shader->msl;
        if ((st.sm1_projected || st.sm1_non_2d || st.depth_compare_mask != 0) &&
            snap.ps_bytecode != nullptr &&
            snap.ps_bytecode_size > 0) {
            ::vitreo::graphics::Sm3Shader specialized =
                ::vitreo::graphics::translate_sm3_to_msl(
                    snap.ps_bytecode, snap.ps_bytecode_size,
                    st.sm1_stage_ttf.data(), st.sm1_stage_ttf.size(),
                    st.sm1_stage_dims.data(), st.depth_compare_mask);
            if (specialized.ok && !specialized.msl.empty()) {
                msl = std::move(specialized.msl);
            }
        }
        if (st.pixel_lod_bias) {
            msl = ::vitreo::graphics::apply_sm3_sampler_lod_bias(std::move(msl));
        }
        if (st.ps_table_fog) {
            msl = ::vitreo::graphics::apply_sm3_table_fog(
                std::move(msl), render_state(D3DRS_FOGTABLEMODE),
                ff.table_fog_w);
        }
        if (st.ps_alpha_test) {
            msl = ::vitreo::graphics::apply_sm3_alpha_test(std::move(msl),
                                                 st.ps_alpha_func);
        }
        if (st.ps_vertex_fog) {
            msl = ::vitreo::graphics::apply_sm3_fog(std::move(msl), true);
        }
        if (st.flat_shading) {
            msl = ::vitreo::graphics::apply_sm3_flat_shading(std::move(msl));
        }
        if (st.ps_srgb_texture_mask != 0) {
            msl = ::vitreo::graphics::apply_sm3_srgb_texture(std::move(msl),
                                                   st.ps_srgb_texture_mask);
        }
        // Last: D3D9 converts the value on its way to the render target,
        // after everything else the pixel pipeline does.
        if (st.ps_srgb_write) {
            msl = ::vitreo::graphics::apply_sm3_srgb_write(std::move(msl));
        }
        if (!st.has_depth) msl = without_depth_output(std::move(msl));
        return msl;
    };
    if (programmable_pair) {
        desc.vertex_shader_msl = specialized_vs_msl();
        desc.fragment_shader_msl = specialized_ps_msl();
        desc.vertex_entry_point = vertex_shader->entry_point;
        desc.fragment_entry_point = pixel_shader->entry_point;
    } else if (programmable_vs) {
        desc.vertex_shader_msl = specialized_vs_msl();
        desc.vertex_entry_point = vertex_shader->entry_point;
        desc.fragment_shader_msl =
            ::vitreo::graphics::generate_ff_fragment_for_sm3_varyings(
                ff, vertex_shader->color_varyings,
                vertex_shader->texcoord_varyings, st.use_vertex_fog_factor);
        desc.fragment_entry_point = "ff_fragment";
        if (desc.fragment_shader_msl.empty()) {
            VITREO_TRACE("[d3d9] Draw: the fixed-function fragment "
                         "companion produced no shader\n");
            return nullptr;
        }
    } else if (programmable_ps) {
        desc.vertex_shader_msl =
            ::vitreo::graphics::generate_ff_vertex_for_sm3_varyings(
                ff, pixel_shader->color_varyings,
                pixel_shader->texcoord_varyings);
        desc.vertex_entry_point = "ff_vertex";
        desc.fragment_shader_msl = specialized_ps_msl();
        desc.fragment_entry_point = pixel_shader->entry_point;
        if (desc.vertex_shader_msl.empty()) {
            VITREO_TRACE("[d3d9] Draw: the fixed-function vertex "
                         "companion produced no shader\n");
            return nullptr;
        }
    } else {
        const ::vitreo::graphics::FFGeneratedShaders shaders =
            ::vitreo::graphics::generate_ff_shaders(ff);
        if (!shaders.valid()) {
            VITREO_TRACE("[d3d9] Draw: the fixed-function shader "
                         "generator produced no shader\n");
            return nullptr;
        }
        desc.vertex_shader_msl = shaders.vertex_msl;
        desc.fragment_shader_msl = shaders.fragment_msl;
        desc.vertex_entry_point = "ff_vertex";
        desc.fragment_entry_point = "ff_fragment";
    }
    if (st.depth_bias != 0.0f) {
        desc.vertex_shader_msl =
            ::vitreo::graphics::apply_vertex_depth_bias(std::move(desc.vertex_shader_msl));
    }
    desc.preserve_invariance = true;
    desc.vertex_attributes = attributes;
    desc.vertex_stride = snap.stream_layout_strides[0];
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        desc.vertex_buffer_strides[slot] = snap.stream_layout_strides[slot];
        desc.vertex_buffer_constant[slot] = constant_stream(snap, slot);
        desc.vertex_buffer_per_instance[slot] =
            st.vertex_buffer_per_instance[slot];
        desc.vertex_buffer_step_rates[slot] =
            st.vertex_buffer_step_rates[slot];
    }
    desc.color_format = d3d9_backend_format(snap.color_format);
    for (u32 slot = 0; slot < snap.color_formats.size(); ++slot) {
        if (snap.render_target_surfaces[slot] != 0) {
            desc.color_formats[slot] =
                d3d9_backend_format(snap.color_formats[slot]);
        }
    }
    desc.depth_attachment = st.has_depth;
    if (snap.rt_depth != nullptr) {
        desc.depth_format = snap.rt_depth->desc().pixel_format;
    }
    desc.blend_enabled = st.blend_enabled;
    desc.source_blend = blend_factor(st.source_blend);
    desc.destination_blend = blend_factor(st.destination_blend);
    desc.blend_operation = blend_operation(st.color_blend_op);
    desc.source_blend_alpha = blend_factor(st.source_blend_alpha);
    desc.destination_blend_alpha =
        blend_factor(st.destination_blend_alpha);
    desc.blend_operation_alpha = blend_operation(st.alpha_blend_op);
    desc.color_write_mask = st.color_writes[0] & 0xF;
    for (u32 slot = 0; slot < st.color_writes.size(); ++slot) {
        desc.color_write_masks[slot] = st.color_writes[slot] & 0xF;
        if (programmable_ps &&
            !pixel_shader->color_outputs_written[slot]) {
            // Learn, Output Color Register: an MRT whose oCn has no
            // shader write must not be updated.  Keep this explicit in
            // the pipeline in addition to omitting the Metal result
            // member for statically absent secondary outputs.
            desc.color_write_masks[slot] = 0;
        }
    }
    desc.color_write_mask = desc.color_write_masks[0];
    desc.sample_count = st.raster_samples;
    desc.cache_key = pipeline_key;
    // The draw is recorded now and waits for its shaders when it is encoded.
    desc.deferred_compile = true;

    auto created = snap.backend->create_pipeline(desc);
    if (!created || !created->valid()) {
        VITREO_TRACE("[d3d9] Draw: the shared backend could not build a "
                     "pipeline for FVF 0x%08x\n",
                     snap.fvf);
        return nullptr;
    }
    ::vitreo::graphics::BackendPipeline* pipeline = created.get();
    queue.store_pipeline(pipeline_key, std::move(created));
    return pipeline;
}

/// The block apply_sm3_sampler_lod_bias() declares after a shader's own.
void append_lod_biases(
    const std::array<float, ::vitreo::graphics::SM3_MAX_SAMPLERS>& biases,
    std::vector<u8>& uniforms) {
    const usize offset = uniforms.size();
    uniforms.resize(offset + sizeof(biases));
    std::memcpy(uniforms.data() + offset, biases.data(), sizeof(biases));
}

/// Uniforms of a programmable vertex shader: its constants, then the
/// viewport, sampler-bias, point-size and clip-plane blocks the
/// specializations read.
template <typename PackConstantsFn>
[[gnu::always_inline]] void pack_programmable_vertex_uniforms(
    D3d9DrawSnapshot& snap, RecordedDrawState& st,
    const PackConstantsFn& pack_shader_constants,
    std::vector<u8>& vertex_uniforms) {
    const ::vitreo::graphics::Sm3Shader* vertex_shader = st.vertex_shader;
    pack_shader_constants(snap.vs_const_f,
                          vertex_shader->float_constant_count,
                          snap.vs_const_i,
                          vertex_shader->int_constant_count, snap.vs_const_b,
                          vertex_shader->bool_constant_count,
                          vertex_uniforms);
    if (vertex_shader->needs_viewport) {
        const float viewport[4] = {
            static_cast<float>(snap.viewport[2]),
            static_cast<float>(snap.viewport[3]), 0.0f, 0.0f};
        const usize offset = vertex_uniforms.size();
        vertex_uniforms.resize(offset + sizeof(viewport));
        std::memcpy(vertex_uniforms.data() + offset, viewport,
                    sizeof(viewport));
    }
    if (st.vertex_lod_bias) append_lod_biases(st.vertex_lod_biases, vertex_uniforms);
    if (st.point_size_output) {
        const float params[4] = {st.point_size, st.point_minimum,
                                 st.point_maximum, 0.0f};
        const usize offset = vertex_uniforms.size();
        vertex_uniforms.resize(offset + sizeof(params));
        std::memcpy(vertex_uniforms.data() + offset, params,
                    sizeof(params));
    }
    if (st.clip_planes_enabled) {
        for (u32 i = 0; i < D3D9_MAX_CLIP_PLANES; ++i) {
            const float* plane = (st.clip_plane_mask & (1u << i)) != 0
                                     ? snap.clip_planes[i].data()
                                     : nullptr;
            const float values[4] = {
                plane != nullptr ? plane[0] : 0.0f,
                plane != nullptr ? plane[1] : 0.0f,
                plane != nullptr ? plane[2] : 0.0f,
                plane != nullptr ? plane[3] : 0.0f};
            const usize offset = vertex_uniforms.size();
            vertex_uniforms.resize(offset + sizeof(values));
            std::memcpy(vertex_uniforms.data() + offset, values,
                        sizeof(values));
        }
    }
}

/// Uniforms of a programmable pixel shader: its constants, then the bump,
/// sampler-bias, table-fog, alpha-test and vertex-fog blocks the
/// specializations read.
template <typename PackConstantsFn, typename RenderStateFn>
[[gnu::always_inline]] void pack_programmable_fragment_uniforms(
    D3d9DrawSnapshot& snap, ::vitreo::graphics::FFPipelineState& ff,
    RecordedDrawState& st, const PackConstantsFn& pack_shader_constants,
    const RenderStateFn& render_state, std::vector<u8>& fragment_uniforms) {
    const ::vitreo::graphics::Sm3Shader* pixel_shader = st.pixel_shader;
    pack_shader_constants(snap.ps_const_f,
                          pixel_shader->float_constant_count,
                          snap.ps_const_i,
                          pixel_shader->int_constant_count, snap.ps_const_b,
                          pixel_shader->bool_constant_count,
                          fragment_uniforms);
    if (pixel_shader->uses_bump_env) {
        // Sm3Shader::uses_bump_env: per stage, (BUMPENVMAT00, 01, 10, 11)
        // then (BUMPENVLSCALE, BUMPENVLOFFSET, 0, 0); the states hold
        // the floats' bits.
        constexpr u32 kStates[] = {D3DTSS_BUMPENVMAT00, D3DTSS_BUMPENVMAT01,
                                   D3DTSS_BUMPENVMAT10, D3DTSS_BUMPENVMAT11,
                                   D3DTSS_BUMPENVLSCALE,
                                   D3DTSS_BUMPENVLOFFSET};
        float bump_env[16][4] = {};
        for (u32 stage = 0; stage < 8; ++stage) {
            const D3d9TextureStageStates& states =
                snap.tables->stage_states[stage];
            float values[6] = {};
            for (u32 k = 0; k < 6; ++k) {
                const u32* const found = states.find(kStates[k]);
                const u32 bits = found != nullptr
                                     ? *found
                                     : d3d9_default_texture_stage_state(
                                           stage, kStates[k]);
                std::memcpy(&values[k], &bits, sizeof(float));
            }
            bump_env[2 * stage][0] = values[0];
            bump_env[2 * stage][1] = values[1];
            bump_env[2 * stage][2] = values[2];
            bump_env[2 * stage][3] = values[3];
            bump_env[2 * stage + 1][0] = values[4];
            bump_env[2 * stage + 1][1] = values[5];
        }
        const usize offset = fragment_uniforms.size();
        fragment_uniforms.resize(offset + sizeof(bump_env));
        std::memcpy(fragment_uniforms.data() + offset, bump_env,
                    sizeof(bump_env));
    }
    if (st.pixel_lod_bias) append_lod_biases(st.pixel_lod_biases, fragment_uniforms);
    if (st.ps_table_fog) {
        const float params[4] = {
            ff.fog_start, ff.fog_end, ff.fog_density, 0.0f};
        const auto fog = color_to_rgba(render_state(D3DRS_FOGCOLOR));
        usize offset = fragment_uniforms.size();
        fragment_uniforms.resize(offset + sizeof(params));
        std::memcpy(fragment_uniforms.data() + offset, params,
                    sizeof(params));
        offset = fragment_uniforms.size();
        fragment_uniforms.resize(offset + sizeof(fog));
        std::memcpy(fragment_uniforms.data() + offset, fog.data(),
                    sizeof(fog));
    }
    if (st.ps_alpha_test && st.ps_alpha_func != 8u && st.ps_alpha_func != 0u) {
        const float extra[4] = {
            static_cast<float>(st.ps_alpha_ref & 0xFFu) / 255.0f, 0.0f, 0.0f,
            0.0f};
        const usize offset = fragment_uniforms.size();
        fragment_uniforms.resize(offset + sizeof(extra));
        std::memcpy(fragment_uniforms.data() + offset, extra, sizeof(extra));
    }
    if (st.ps_vertex_fog) {
        const auto fog = color_to_rgba(render_state(D3DRS_FOGCOLOR));
        const usize offset = fragment_uniforms.size();
        fragment_uniforms.resize(offset + sizeof(fog));
        std::memcpy(fragment_uniforms.data() + offset, fog.data(),
                    sizeof(fog));
    }
}

/// Topology, vertex/index buffers, instance count, uniforms, blend colour
/// and depth bias of the draw call.
template <typename RenderStateFn, typename StateFloatFn>
[[gnu::always_inline]] void fill_recorded_draw_geometry(D3d9DrawSnapshot& snap, RecordedDrawState& st,
                                 ::vitreo::graphics::BackendDrawCall& call,
                                 std::vector<u8>& vertex_uniforms,
                                 std::vector<u8>& fragment_uniforms,
                                 const RenderStateFn& render_state,
                                 const StateFloatFn& state_float) {
    switch (snap.primitive_type) {
    case D3DPT_POINTLIST:
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::PointList;
        break;
    case D3DPT_LINELIST:
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::LineList;
        break;
    case D3DPT_LINESTRIP:
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::LineStrip;
        break;
    case D3DPT_TRIANGLESTRIP:
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::TriangleStrip;
        break;
    default:
        call.topology = ::vitreo::graphics::BackendPrimitiveTopology::TriangleList;
        break;
    }
    call.vertex_buffer = snap.streams[0].backend;
    call.vertex_buffer_offset = snap.streams[0].offset;
    for (u32 slot = 0; slot < D3D9_MAX_STREAMS; ++slot) {
        if (!snap.stream_used[slot] || snap.streams[slot].backend == nullptr) {
            continue;
        }
        call.vertex_buffers[slot] = snap.streams[slot].backend;
        call.vertex_buffer_offsets[slot] = snap.streams[slot].offset;
    }
    if (snap.indexed) {
        call.index_buffer = snap.index_backend;
        call.index_32bit = snap.index_format == D3DFMT_INDEX32;
        call.index_buffer_offset =
            snap.index_start * (call.index_32bit ? 4u : 2u);
        call.index_count = snap.element_count;
        call.base_vertex = snap.base_vertex;
    } else {
        call.first_vertex = snap.first_vertex;
        call.vertex_count = snap.element_count;
    }
    call.instance_count = st.instance_count;
    call.vertex_constants = vertex_uniforms.data();
    call.vertex_constants_size = vertex_uniforms.size();
    call.fragment_constants = fragment_uniforms.data();
    call.fragment_constants_size = fragment_uniforms.size();
    call.blend_color = color_to_rgba(render_state(D3DRS_BLENDFACTOR));
    // Learn, "Depth Bias (Direct3D 9)": offset = m * SLOPESCALEDEPTHBIAS +
    // DEPTHBIAS, on triangles only. Metal's slope term is the same; the
    // constant one is in the vertex shader (apply_vertex_depth_bias).
    if (d3d9_draws_triangles(snap.primitive_type)) {
        call.depth_bias_slope_scale = state_float(D3DRS_SLOPESCALEDEPTHBIAS);
    }
}

/// Pixel and vertex textures and samplers of the draw call; an unbacked
/// stage samples the white texture.
[[gnu::always_inline]] void bind_recorded_draw_textures(D3d9DrawSnapshot& snap,
                                 ::vitreo::graphics::FFPipelineState& ff,
                                 RecordedDrawState& st,
                                 ::vitreo::graphics::BackendDrawCall& call) {
    const bool programmable_vs = st.programmable_vs;
    const bool programmable_ps = st.programmable_ps;
    const ::vitreo::graphics::Sm3Shader* vertex_shader = st.vertex_shader;
    const ::vitreo::graphics::Sm3Shader* pixel_shader = st.pixel_shader;

    // ps_2_0 and later read sixteen samplers, s0..s15 (Learn, "ps_2_0
    // Registers"); the fixed function reads the eight texture stages.
    constexpr u32 kLowSlots = ::vitreo::graphics::BACKEND_MAX_TEXTURE_SLOTS;
    static_assert(kLowSlots + ::vitreo::graphics::BACKEND_UPPER_TEXTURE_SLOTS == D3D9_MAX_SAMPLERS);
    const u32 texture_slots = programmable_ps ? static_cast<u32>(D3D9_MAX_SAMPLERS)
                                              : std::min(ff.active_texture_stages, kLowSlots);
    for (u32 slot = 0; slot < texture_slots; ++slot) {
        if (programmable_ps && !pixel_shader->samplers_used[slot]) {
            continue;
        }
        const bool upper = slot >= kLowSlots;
        if (upper && !st.upper_textures) {
            call.upper_fragment_textures = &st.upper_textures.emplace();
        }
        const ::vitreo::graphics::BackendTexture2D*& bound_2d =
            upper ? st.upper_textures->textures[slot - kLowSlots] : call.textures[slot];
        const D3d9DrawSnapshot::TextureSnap& tex = snap.textures[slot];
        if (tex.tex2d != nullptr) {
            bound_2d = tex.tex2d;
        } else if (tex.tex3d != nullptr) {
            (upper ? st.upper_textures->textures_3d[slot - kLowSlots] : call.textures_3d[slot]) =
                tex.tex3d;
        } else {
            if (tex.missing_backing) {
                static u32 missing_backing = 0;
                ++missing_backing;
                if (missing_backing <= 8 || (missing_backing & 0x3FFu) == 0) {
                    VITREO_TRACE("[d3d9] Draw: stage %u has texture 0x%08x "
                                 "with no shared-core backing #%u — sampling "
                                 "opaque white\n",
                                 slot, tex.com_id, missing_backing);
                }
            }
            if (snap.white_texture == nullptr) {
                continue;
            }
            bound_2d = snap.white_texture;
        }

        const auto sampler_state = [&](u32 which) {
            const u32* const found =
                snap.tables->sampler_states[slot].find(which);
            return found != nullptr ? *found
                                    : d3d9_default_sampler_state(which);
        };
        ::vitreo::graphics::BackendSamplerDesc& sampler =
            upper ? st.upper_textures->samplers[slot - kLowSlots] : call.samplers[slot];
        sampler.min_filter = texture_filter(sampler_state(D3DSAMP_MINFILTER));
        sampler.mag_filter = texture_filter(sampler_state(D3DSAMP_MAGFILTER));
        const u32 mip_texf = sampler_state(D3DSAMP_MIPFILTER);
        sampler.mipmaps_enabled = mip_texf != 0;
        sampler.mip_filter = texture_filter(mip_texf);
        sampler.address_u = address_mode(sampler_state(D3DSAMP_ADDRESSU));
        sampler.address_v = address_mode(sampler_state(D3DSAMP_ADDRESSV));
        sampler.address_w = address_mode(sampler_state(D3DSAMP_ADDRESSW));
        sampler.border_color = sampler_state(D3DSAMP_BORDERCOLOR);
        sampler.max_anisotropy =
            max_anisotropy(sampler_state(D3DSAMP_MINFILTER), sampler_state(D3DSAMP_MAXANISOTROPY));
        sampler.lod_bias =
            sampler_lod_bias_value(sampler_state(D3DSAMP_MIPMAPLODBIAS));
        // D3DSAMP_MAXMIPLEVEL names the most *detailed* mip the sampler may
        // use (0 = the whole chain), which is a minimum LOD clamp. Ignoring it
        // samples sharper levels than the guest allowed.
        sampler.lod_min_clamp =
            static_cast<float>(sampler_state(D3DSAMP_MAXMIPLEVEL));
        if (((st.depth_compare_mask >> slot) & 1u) != 0) {
            // In light (1) unless the reference is greater than the depth.
            sampler.comparison_enabled = true;
            sampler.comparison = ::vitreo::graphics::BackendCompare::LessEqual;
        }
    }
    if (programmable_vs) {
        for (u32 slot = 0;
             slot < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT; ++slot) {
            if (!vertex_shader->samplers_used[slot]) continue;
            const D3d9DrawSnapshot::TextureSnap& tex =
                snap.vertex_textures[slot];
            if (tex.tex2d != nullptr) {
                if (tex.tex2d->desc().depth_stencil) {
                    d3d9_log_unimplemented_once(
                        "d3d9!SetTexture",
                        "reading a depth texture in a vertex shader: "
                        "the stored depth is returned, not a comparison");
                }
                call.vertex_textures[slot] = tex.tex2d;
            } else if (tex.tex3d != nullptr) {
                call.vertex_textures_3d[slot] = tex.tex3d;
            } else if (snap.white_texture != nullptr) {
                call.vertex_textures[slot] = snap.white_texture;
            }

            const auto sampler_state = [&](u32 which) {
                const u32* const found =
                    snap.tables->vertex_sampler_states[slot].find(which);
                return found != nullptr ? *found
                                        : d3d9_default_sampler_state(which);
            };
            ::vitreo::graphics::BackendSamplerDesc& sampler =
                call.vertex_samplers[slot];
            sampler.min_filter =
                texture_filter(sampler_state(D3DSAMP_MINFILTER));
            sampler.mag_filter =
                texture_filter(sampler_state(D3DSAMP_MAGFILTER));
            const u32 mip_texf = sampler_state(D3DSAMP_MIPFILTER);
            sampler.mipmaps_enabled = mip_texf != 0;
            sampler.mip_filter = texture_filter(mip_texf);
            sampler.address_u =
                address_mode(sampler_state(D3DSAMP_ADDRESSU));
            sampler.address_v =
                address_mode(sampler_state(D3DSAMP_ADDRESSV));
            sampler.address_w =
                address_mode(sampler_state(D3DSAMP_ADDRESSW));
            sampler.border_color = sampler_state(D3DSAMP_BORDERCOLOR);
            // Learn: anisotropic filtering is not supported for vertex
            // samplers; MAXANISOTROPY is ignored.
            sampler.max_anisotropy = 1;
            sampler.lod_bias =
                sampler_lod_bias_value(sampler_state(D3DSAMP_MIPMAPLODBIAS));
        }
    }
}

/// Viewport (with the D3D9 half-pixel shift), scissor, cull and depth state
/// of the draw call.
template <typename RenderStateFn>
[[gnu::always_inline]] void fill_recorded_draw_raster(D3d9DrawSnapshot& snap,
                               ::vitreo::graphics::FFPipelineState& ff,
                               RecordedDrawState& st,
                               ::vitreo::graphics::BackendDrawCall& call,
                               const RenderStateFn& render_state) {
    const bool programmable_vs = st.programmable_vs;
    const ::vitreo::graphics::Sm3Shader* vertex_shader = st.vertex_shader;

    float min_z = 0.0f;
    float max_z = 1.0f;
    std::memcpy(&min_z, &snap.viewport[4], sizeof(min_z));
    std::memcpy(&max_z, &snap.viewport[5], sizeof(max_z));
    const float vp_x = static_cast<float>(snap.viewport[0]);
    const float vp_y = static_cast<float>(snap.viewport[1]);
    float vp_w = static_cast<float>(snap.viewport[2]);
    float vp_h = static_cast<float>(snap.viewport[3]);
    const float rt_w_f = static_cast<float>(snap.color_width);
    const float rt_h_f = static_cast<float>(snap.color_height);
    if (vp_x + vp_w > rt_w_f) vp_w = std::max(0.0f, rt_w_f - vp_x);
    if (vp_y + vp_h > rt_h_f) vp_h = std::max(0.0f, rt_h_f - vp_y);
    // D3D9 puts pixel centres on integer window coordinates; Metal puts them
    // at +0.5 (Learn, "Directly Mapping Texels to Pixels (Direct3D 9)").
    // Geometry that goes through the viewport transform therefore lands
    // half a pixel further right and down on Windows: applications bake a
    // -0.5 into full-screen quads for exactly this, and without the shift
    // they lose the last row and column (D3D9OracleTest replay of a Sims 3
    // frame: 529 of 674 draws one pixel up-left). Pretransformed positions
    // (XYZRHW, a vertex shader's POSITIONT) already add the half pixel when
    // mapped to clip space, so their viewport stays unshifted.
    const bool pretransformed =
        programmable_vs
            ? vertex_shader != nullptr && vertex_shader->needs_viewport
            : (ff.fvf_flags & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    const float half_pixel = pretransformed ? 0.0f : 0.5f;
    call.viewport = {vp_x + half_pixel, vp_y + half_pixel, vp_w, vp_h, min_z, max_z};
    call.scissor_enabled = render_state(D3DRS_SCISSORTESTENABLE) != 0;
    if (call.scissor_enabled) {
        call.scissor = snap.scissor;
        if (call.scissor[2] > static_cast<i32>(snap.color_width)) {
            call.scissor[2] = static_cast<i32>(snap.color_width);
        }
        if (call.scissor[3] > static_cast<i32>(snap.color_height)) {
            call.scissor[3] = static_cast<i32>(snap.color_height);
        }
    } else {
        call.scissor = {0, 0, static_cast<i32>(snap.color_width),
                        static_cast<i32>(snap.color_height)};
    }

    const auto cull = translate_d3d9_cull_mode(render_state(D3DRS_CULLMODE));
    call.cull_mode = cull.cull_mode;
    call.front_counter_clockwise = cull.front_counter_clockwise;
    call.depth_test_enabled = st.has_depth && render_state(D3DRS_ZENABLE) != 0;
    call.depth_write_enabled =
        call.depth_test_enabled && render_state(D3DRS_ZWRITEENABLE) != 0;
    call.depth_compare = compare_function(render_state(D3DRS_ZFUNC));

    // The stencil test runs with D3DRS_ZENABLE off too; a depth format
    // without stencil bits has nothing to test.
    if (st.has_depth && snap.depth_has_stencil && render_state(D3DRS_STENCILENABLE) != 0) {
        call.stencil_test_enabled = true;
        call.stencil_read_mask = static_cast<u8>(render_state(D3DRS_STENCILMASK));
        call.stencil_write_mask = static_cast<u8>(render_state(D3DRS_STENCILWRITEMASK));
        call.stencil_reference = render_state(D3DRS_STENCILREF) & 0xFFu;
        const auto face = [&](u32 fail, u32 depth_fail, u32 pass, u32 function) {
            return ::vitreo::graphics::BackendStencilFaceDesc{
                stencil_operation(render_state(fail)),
                stencil_operation(render_state(depth_fail)),
                stencil_operation(render_state(pass)),
                compare_function(render_state(function))};
        };
        // Learn, D3DRS_TWOSIDEDSTENCILMODE: D3DRS_STENCIL* for clockwise
        // triangles, D3DRS_CCW_STENCIL* for counter-clockwise ones; off, the
        // first set is for all.
        const auto clockwise = face(D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL,
                                    D3DRS_STENCILPASS, D3DRS_STENCILFUNC);
        const auto counter_clockwise =
            render_state(D3DRS_TWOSIDEDSTENCILMODE) != 0
                ? face(D3DRS_CCW_STENCILFAIL, D3DRS_CCW_STENCILZFAIL,
                       D3DRS_CCW_STENCILPASS, D3DRS_CCW_STENCILFUNC)
                : clockwise;
        call.front_stencil = call.front_counter_clockwise ? counter_clockwise : clockwise;
        call.back_stencil = call.front_counter_clockwise ? clockwise : counter_clockwise;
    }

    // D3DFILLMODE: 1 point, 2 wireframe, 3 solid.
    const u32 fill = render_state(D3DRS_FILLMODE);
    if (fill == 2u) {
        call.fill_mode = ::vitreo::graphics::BackendFillMode::Lines;
    } else if (fill == 1u) {
        static bool reported = false;
        if (!std::exchange(reported, true)) {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED d3d9!Draw: D3DFILL_POINT "
                                 "(filled solid)\n");
        }
    }
}

} // namespace

const char* D3D9Manager::execute_recorded_draw(D3d9DrawSnapshot& snap) {
    if (snap.render_pass == nullptr || snap.backend == nullptr ||
        snap.tables == nullptr) {
        return "no render pass, device or state";
    }

    const bool programmable_vs = snap.programmable_vs;
    const bool programmable_ps = snap.programmable_ps;
    const bool programmable_pair = snap.programmable_pair;
    const bool fixed_function_only = snap.fixed_function_only;
    const ::vitreo::graphics::Sm3Shader* vertex_shader = snap.vs_translated;
    const ::vitreo::graphics::Sm3Shader* pixel_shader = snap.ps_translated;
    if ((programmable_vs && vertex_shader == nullptr) ||
        (programmable_ps && pixel_shader == nullptr)) {
        return "a shader has no translation";
    }

    std::vector<::vitreo::graphics::BackendVertexAttribute> attributes;
    ::vitreo::graphics::FFPipelineState ff{};
    bool need_ff = fixed_function_only || !programmable_pair;
    u64 shader_hash = 0;

    if (!collect_draw_vertex_attributes(snap, programmable_vs, vertex_shader,
                                        attributes)) {
        return "the vertex layout does not fit the shader";
    }

    if (need_ff) {
        if (!build_ff_state(snap, ff)) {
            return "the fixed-function state has no shader translation";
        }
        if (snap.fvf == 0 && !snap.elements.empty()) {
            if (!rebuild_declaration_ff_layout(snap, programmable_vs, ff,
                                               attributes)) {
                return "the declaration does not fit the fixed-function state";
            }
        }
    }

    RecordedDrawState st{};
    st.programmable_vs = programmable_vs;
    st.programmable_ps = programmable_ps;
    st.programmable_pair = programmable_pair;
    st.vertex_shader = vertex_shader;
    st.pixel_shader = pixel_shader;

    const auto state_value = [&](u32 which) {
        const u32* const found = snap.tables->render_states.find(which);
        return found != nullptr
                   ? *found
                   : d3d9_default_render_state(which, snap.auto_depth_stencil);
    };
    st.flat_shading = state_value(D3DRS_SHADEMODE) == 1u;
    st.point_size_output = snap.primitive_type == D3DPT_POINTLIST;
    st.clip_plane_mask =
        state_value(D3DRS_CLIPPING) != 0
            ? state_value(D3DRS_CLIPPLANEENABLE) & 0x3Fu
            : 0u;
    st.clip_planes_enabled = st.clip_plane_mask != 0;
    const auto state_float = [&](u32 which) {
        const u32 bits = state_value(which);
        float value = 0.0f;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    };
    if (d3d9_draws_triangles(snap.primitive_type)) {
        // The viewport scales z by MaxZ - MinZ after the vertex shader.
        float z[2]{};
        std::memcpy(z, &snap.viewport[4], sizeof(z));
        const float bias = state_float(D3DRS_DEPTHBIAS);
        if (std::isfinite(bias) && z[1] > z[0]) st.depth_bias = bias / (z[1] - z[0]);
    }
    st.point_minimum =
        std::max(0.0f, state_float(D3DRS_POINTSIZE_MIN));
    st.point_maximum = std::min(
        256.0f, std::max(0.0f, state_float(D3DRS_POINTSIZE_MAX)));
    st.point_size = std::max(
        st.point_minimum,
        std::min(state_float(D3DRS_POINTSIZE), st.point_maximum));
    st.use_vertex_fog_factor =
        programmable_vs && vertex_shader->writes_fog &&
        state_value(D3DRS_FOGENABLE) != 0 &&
        state_value(D3DRS_FOGTABLEMODE) == 0;
    if (st.use_vertex_fog_factor) {
        ff.fog_mode = ::vitreo::graphics::FogMode::Linear;
    }

    const auto sampler_lod_bias = [&](u32 slot, bool vertex) {
        const auto& states = vertex ? snap.tables->vertex_sampler_states[slot]
                                    : snap.tables->sampler_states[slot];
        const u32* const found = states.find(D3DSAMP_MIPMAPLODBIAS);
        return sampler_lod_bias_value(
            found != nullptr
                ? *found
                : d3d9_default_sampler_state(D3DSAMP_MIPMAPLODBIAS));
    };
    for (u32 slot = 0; slot < ::vitreo::graphics::SM3_MAX_SAMPLERS; ++slot) {
        st.pixel_lod_biases[slot] = sampler_lod_bias(slot, false);
        if (slot < D3D9_VERTEX_TEXTURE_SAMPLER_COUNT) {
            st.vertex_lod_biases[slot] = sampler_lod_bias(slot, true);
        }
    }

    if (programmable_vs) shader_hash = std::rotl(snap.vs_code_hash, 1) + 1;
    if (programmable_ps) shader_hash = std::rotl(shader_hash, 31) ^ snap.ps_code_hash;
    if (!programmable_pair) shader_hash = std::rotl(shader_hash, 31) ^ ff.hash();

    const auto render_state = [&](u32 which) { return state_value(which); };
    read_recorded_blend_state(snap, st, render_state);

    // VITREO_D3D9_DECL_AUDIT=1: report any declaration element that cannot
    // legally be fetched from the stream it names. Each of these makes the
    // shader read a neighbouring vertex's bytes or past the buffer, which
    // shows up as displaced vertices with correct topology. Reported once
    // per distinct violation so
    // a per-frame offender does not flood the log.
    const bool decl_audit = switches::d3d9::d3d9_decl_audit.enabled();
    // VITREO_D3D9_LAYOUT_LOG: every distinct (vertex shader, vertex layout)
    // pair once -- element format, usage, offset, stream stride and
    // frequency -- so a draw seen on screen can be matched to the shader
    // VITREO_D3D9_SHADER_DUMP wrote for that vertex-shader object.
    const bool layout_log = switches::d3d9::d3d9_layout_log.enabled();
    if (layout_log) {
        log_recorded_draw_layout(snap);
    }
    if (decl_audit) {
        audit_recorded_draw_declaration(snap, shader_hash);
    }

    compute_recorded_stream_instancing(snap, st);
    mix_recorded_pipeline_key(snap, ff, attributes, shader_hash, st,
                              render_state, state_value);

    auto& queue = D3d9SubmitQueue::instance();
    ::vitreo::graphics::BackendPipeline* pipeline = queue.cached_pipeline(st.pipeline_key);
    if (pipeline == nullptr || !pipeline->valid()) {
        pipeline = create_recorded_draw_pipeline(snap, ff, attributes, st,
                                                 queue, render_state);
        if (pipeline == nullptr) {
            return "no pipeline for its state";
        }
    }

    // execute_recorded_draw runs only on the serial D3D9 command-stream
    // worker. Keep its transient packing buffers on that worker so repeated
    // draws retain capacity instead of allocating two vectors per draw.
    static thread_local std::vector<u8> vertex_uniforms;
    static thread_local std::vector<u8> fragment_uniforms;
    vertex_uniforms.clear();
    fragment_uniforms.clear();
    const auto pack_shader_constants =
        [](const std::vector<float>& floats, u32 float_count,
           const std::vector<i32>& ints, u32 int_count,
           const std::vector<u32>& bools, u32 bool_count, std::vector<u8>& out) {
            const usize float_bytes =
                static_cast<usize>(std::max(float_count, 1u)) * 4 *
                sizeof(float);
            const usize int_bytes =
                static_cast<usize>(int_count) * 4 * sizeof(i32);
            const usize bool_bytes = static_cast<usize>(bool_count) * sizeof(i32);
            const usize used = float_bytes + int_bytes + bool_bytes;
            const usize total = (used + 15u) & ~static_cast<usize>(15u);
            out.assign(total, 0);
            if (!floats.empty()) {
                std::memcpy(out.data(), floats.data(),
                            std::min(float_bytes, floats.size() * sizeof(float)));
            }
            if (int_bytes > 0 && !ints.empty()) {
                std::memcpy(out.data() + float_bytes, ints.data(),
                            std::min(int_bytes, ints.size() * sizeof(i32)));
            }
            if (bool_bytes > 0) {
                i32* dest = reinterpret_cast<i32*>(out.data() + float_bytes +
                                                   int_bytes);
                const u32 n = std::min<u32>(
                    bool_count, static_cast<u32>(bools.size()));
                for (u32 i = 0; i < n; ++i) {
                    dest[i] = bools[i] != 0 ? 1 : 0;
                }
            }
        };
    if (programmable_vs) {
        pack_programmable_vertex_uniforms(snap, st, pack_shader_constants,
                                          vertex_uniforms);
    } else {
        pack_vertex_uniforms(snap, ff, vertex_uniforms);
    }
    if (st.depth_bias != 0.0f) {
        const float bias[4] = {st.depth_bias, 0.0f, 0.0f, 0.0f};
        const usize offset = (vertex_uniforms.size() + 15u) & ~static_cast<usize>(15u);
        vertex_uniforms.resize(offset + sizeof(bias));
        std::memcpy(vertex_uniforms.data() + offset, bias, sizeof(bias));
    }
    if (programmable_ps) {
        pack_programmable_fragment_uniforms(snap, ff, st, pack_shader_constants,
                                            render_state, fragment_uniforms);
    } else {
        pack_fragment_uniforms(snap, ff, fragment_uniforms);
    }

    ::vitreo::graphics::BackendDrawCall call{};
    call.pipeline = pipeline;
    fill_recorded_draw_geometry(snap, st, call, vertex_uniforms,
                                fragment_uniforms, render_state, state_float);
    bind_recorded_draw_textures(snap, ff, st, call);
    fill_recorded_draw_raster(snap, ff, st, call, render_state);

    if (!snap.render_pass->count_into(snap.occlusion_interval)) {
        return "no pass counts into the open occlusion queries' interval";
    }
    if (!snap.render_pass->draw(call)) {
        return "the graphics backend rejected the call";
    }
    return nullptr;
}

} // namespace vitreo::winapi::d3d9
