// SPDX-License-Identifier: LGPL-2.1-only

/// @file d3d12_pipeline.cpp
/// @brief ID3D12RootSignature and ID3D12PipelineState: root signature
/// creation (through the root-signature pass's parser), graphics and compute
/// pipeline state creation, shader translation, and the backend pipelines a
/// draw needs.
///
/// Shaders are DXBC (SM 4.0-5.1) through the existing translator; DXIL (SM 6)
/// is lowered to SM 5.1 first (read_shader_bytes, graphics/shaders/dxil_to_dxbc).
/// Vertex, pixel and compute shaders read their registers from descriptor
/// tables (Metal Tier-2 argument buffers), one per register class: set 0 = b#,
/// 1 = t#, 2 = s#, 3 = u#. Geometry, hull and domain shaders are the D3D11
/// compute lowering. A stage whose resources fit the flat constant-buffer
/// window stays flat; shader model 5.1 and any texture, sampler or other
/// resource use those same descriptor tables. Descriptor set 4, the expansion
/// buffers, stays on the flat expansion window.

#include "winapi/graphics/d3d12/d3d12_internal.hpp"
#include "winapi/graphics/d3d12/d3d12_switches.hpp"
#include "graphics/common/autorelease_scope.hpp"
#include "graphics/shaders/dxbc_vitreo_ext.hpp"
#include "winapi/graphics/d3d11/d3d11_format_caps.hpp"
#include "winapi/graphics/d3d11/d3d11_vertex_formats.hpp"
#include "graphics/contracts/format_converter.hpp"
#include "graphics/shaders/compile_profile.hpp"
#include "graphics/shaders/minmax_reduction.hpp"
#include "graphics/shaders/dxbc_parser.hpp"
#include "graphics/shaders/dxbc_to_spirv.hpp"
#include "winapi/graphics/common/d3d_sampler.hpp"
#include "graphics/shaders/dxbc_vitreo_ext.hpp"
#include "graphics/shaders/dxil_container.hpp"
#include "graphics/shaders/dxil_to_dxbc.hpp"
#include "graphics/shaders/gs_passthrough.hpp"
#include "graphics/shaders/ia_cut_rewrite.hpp"
#include "graphics/shaders/ia_resolve.hpp"
#include "graphics/shaders/indirect_count.hpp"
#include "graphics/shaders/raster_emulation.hpp"
#include "graphics/shaders/spirv_dispatch_base.hpp"
#include "graphics/shaders/spirv_to_msl.hpp"
#include "graphics/shaders/tessellator.hpp"
#include "core/memory/guest_memory.hpp"

#if __has_include("winapi/graphics/d3d12/d3d12_root_signature.hpp")
#include "winapi/graphics/d3d12/d3d12_root_signature.hpp"
#define VITREO_D3D12_ROOT_SIGNATURE_PARSER 1
#endif

#include <algorithm>
#include <pthread.h>
#include <array>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

namespace vitreo::winapi::inline d3d12 {
namespace {

// D3D_NAME (d3dcommon.h), stored in DxbcSignatureElement::system_value_type.
// The same values the D3D11 geometry frontend matches.
constexpr u32 D3D_NAME_POSITION = 1;
constexpr u32 D3D_NAME_CLIP_DISTANCE = 2;
constexpr u32 D3D_NAME_CULL_DISTANCE = 3;
constexpr u32 D3D_NAME_INSTANCE_ID = 8;
constexpr u32 D3D_NAME_RENDER_TARGET_ARRAY_INDEX = 4;
constexpr u32 D3D_NAME_VIEWPORT_ARRAY_INDEX = 5;
constexpr u32 D3D_NAME_BARYCENTRICS = 23;

/// The container of a shader a pipeline keeps.
[[nodiscard]] ::vitreo::graphics::DxbcContainer parse_kept(const SharedBytes& bytecode) {
    const std::vector<u8> bytes = bytecode;
    return ::vitreo::graphics::parse_dxbc(bytes.data(), bytes.size());
}

/// A pixel shader whose input signature holds SV_Barycentrics.
[[nodiscard]] static bool reads_barycentrics(const SharedBytes& bytecode) {
    const auto ps = parse_kept(bytecode);
    return std::any_of(ps.input_signature.begin(), ps.input_signature.end(),
                       [](const ::vitreo::graphics::DxbcSignatureElement& e) {
                           return e.system_value_type == D3D_NAME_BARYCENTRICS;
                       });
}

/// u# table size for every stage. SM 5.0 declares at most 64 UAV registers
/// (D3D11_1_UAV_SLOT_COUNT); the table only has to cover what a shader can
/// name, and an unused slot costs eight bytes.
constexpr u32 UAV_TABLE_SLOTS = D3D12_UAV_SLOT_COUNT;

/// GetCachedBlob's blob: magic, version, reserved, the description digest.
constexpr char kCachedPsoMagic[8] = {'V', 'T', 'R', 'M', 'P', 'S', 'O', '1'};
constexpr u32 kCachedPsoVersion = 1;
constexpr usize kCachedPsoBytes = 24;

[[nodiscard]] bool fourcc_present(const std::vector<u8>& bytes,
                                  const char* fourcc) {
    // A DXBC container: "DXBC", 16-byte hash, version, size, part count, then
    // the part offsets (Learn, "Shader Model 5 assembly"; the layout
    // parse_dxbc reads). Each part begins with its FourCC.
    if (bytes.size() < 32 || std::memcmp(bytes.data(), "DXBC", 4) != 0) {
        return false;
    }
    u32 parts = 0;
    std::memcpy(&parts, bytes.data() + 28, 4);
    for (u32 index = 0; index < parts && 32 + index * 4 + 4 <= bytes.size();
         ++index) {
        u32 offset = 0;
        std::memcpy(&offset, bytes.data() + 32 + index * 4, 4);
        if (offset + 4 <= bytes.size() &&
            std::memcmp(bytes.data() + offset, fourcc, 4) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] u32 register_high_water(
    const std::vector<::vitreo::graphics::DxbcResourceBinding>& bindings) {
    u32 high = 0;
    for (const auto& binding : bindings) {
        const u32 count = binding.bind_count == 0 ? 1u : binding.bind_count;
        high = std::max(high, binding.bind_point + count);
    }
    return high;
}

[[nodiscard]] bool semantic_equal(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (usize i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] ::vitreo::graphics::BackendBlendFactor blend_factor(u32 v) {
    using F = ::vitreo::graphics::BackendBlendFactor;
    switch (v) {
    case D3D12_BLEND_ZERO: return F::Zero;
    case D3D12_BLEND_ONE: return F::One;
    case D3D12_BLEND_SRC_COLOR: return F::SourceColor;
    case D3D12_BLEND_INV_SRC_COLOR: return F::OneMinusSourceColor;
    case D3D12_BLEND_SRC_ALPHA: return F::SourceAlpha;
    case D3D12_BLEND_INV_SRC_ALPHA: return F::OneMinusSourceAlpha;
    case D3D12_BLEND_DEST_ALPHA: return F::DestinationAlpha;
    case D3D12_BLEND_INV_DEST_ALPHA: return F::OneMinusDestinationAlpha;
    case D3D12_BLEND_DEST_COLOR: return F::DestinationColor;
    case D3D12_BLEND_INV_DEST_COLOR: return F::OneMinusDestinationColor;
    case D3D12_BLEND_SRC_ALPHA_SAT: return F::SourceAlphaSaturated;
    case D3D12_BLEND_BLEND_FACTOR: return F::BlendColor;
    case D3D12_BLEND_INV_BLEND_FACTOR: return F::OneMinusBlendColor;
    case D3D12_BLEND_SRC1_COLOR: return F::Source1Color;
    case D3D12_BLEND_INV_SRC1_COLOR: return F::OneMinusSource1Color;
    case D3D12_BLEND_SRC1_ALPHA: return F::Source1Alpha;
    case D3D12_BLEND_INV_SRC1_ALPHA: return F::OneMinusSource1Alpha;
    default: return F::One;
    }
}

[[nodiscard]] bool blend_factor_valid(u32 v) {
    return (v >= D3D12_BLEND_ZERO && v <= D3D12_BLEND_SRC_ALPHA_SAT) ||
           (v >= D3D12_BLEND_BLEND_FACTOR && v <= D3D12_BLEND_INV_SRC1_ALPHA);
}

[[nodiscard]] bool second_blend_source(u32 factor) {
    return factor >= D3D12_BLEND_SRC1_COLOR && factor <= D3D12_BLEND_INV_SRC1_ALPHA;
}

[[nodiscard]] bool uses_second_blend_source(const RenderTargetBlend& blend) {
    return blend.blend_enable &&
           (second_blend_source(blend.src_blend) || second_blend_source(blend.dest_blend) ||
            second_blend_source(blend.src_blend_alpha) ||
            second_blend_source(blend.dest_blend_alpha));
}

[[nodiscard]] ::vitreo::graphics::BackendBlendOperation blend_op(u32 v) {
    using O = ::vitreo::graphics::BackendBlendOperation;
    switch (v) {
    case D3D12_BLEND_OP_SUBTRACT: return O::Subtract;
    case D3D12_BLEND_OP_REV_SUBTRACT: return O::ReverseSubtract;
    case D3D12_BLEND_OP_MIN: return O::Min;
    case D3D12_BLEND_OP_MAX: return O::Max;
    default: return O::Add;
    }
}

[[nodiscard]] ::vitreo::graphics::BackendPrimitiveClass primitive_class(u32 type) {
    switch (type) {
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT:
        return ::vitreo::graphics::BackendPrimitiveClass::Point;
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE:
        return ::vitreo::graphics::BackendPrimitiveClass::Line;
    case D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE:
        return ::vitreo::graphics::BackendPrimitiveClass::Triangle;
    default:
        return ::vitreo::graphics::BackendPrimitiveClass::Unspecified;
    }
}

struct Bytecode {
    GuestAddr pointer{0};
    u64 size{0};
    [[nodiscard]] bool present() const { return pointer != 0 && size != 0; }
};

}  // namespace

// =============================================================================
// Root signatures
// =============================================================================

#if VITREO_D3D12_ROOT_SIGNATURE_PARSER
namespace {

/// The binding form of a parsed root signature: every range's offset from its
/// table start resolved (D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND follows the
/// previous range), and static samplers as sampler states.
[[nodiscard]] std::shared_ptr<const RootLayout> make_root_layout(
    const RootSignatureDesc& desc) {
    auto layout = std::make_shared<RootLayout>();
    layout->flags = desc.flags;
    layout->version = desc.version;
    for (const auto& parameter : desc.parameters) {
        BindingParameter out{};
        out.type = parameter.parameter_type;
        out.visibility = parameter.shader_visibility;
        out.shader_register = parameter.shader_register;
        out.space = parameter.register_space;
        out.num_32bit_values = parameter.num_32bit_values;
        out.flags = parameter.flags;
        u32 cursor = 0;
        for (const auto& range : parameter.ranges) {
            BindingRange r{};
            r.type = range.range_type;
            r.count = range.num_descriptors;
            r.base_register = range.base_shader_register;
            r.space = range.register_space;
            r.flags = range.flags;
            r.table_offset =
                range.offset_in_descriptors_from_table_start ==
                        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND
                    ? cursor
                    : range.offset_in_descriptors_from_table_start;
            cursor = r.count == 0xFFFFFFFFu ? r.table_offset
                                             : r.table_offset + r.count;
            out.ranges.push_back(r);
        }
        layout->parameters.push_back(std::move(out));
    }
    for (const auto& sampler : desc.static_samplers) {
        ::vitreo::graphics::compile_profile::note(::vitreo::graphics::compile_profile::StaticSamplerCreated);
        if (d3d_minmax_reduction_filter(sampler.filter)) {
            ::vitreo::graphics::compile_profile::note(::vitreo::graphics::compile_profile::StaticSamplerMinMax);
            // Before any pipeline can use this root signature: shaders now
            // compile with the reduction (graphics/shaders/minmax_reduction.hpp).
            if (::vitreo::graphics::enable_minmax_reduction()) {
                d3d12_diag("first MINIMUM_/MAXIMUM_ static sampler (filter 0x%x): "
                           "table reductions compile in from now on", sampler.filter);
            }
        }
        BindingSampler out{};
        out.state.filter = sampler.filter;
        out.state.address_u = sampler.address_u;
        out.state.address_v = sampler.address_v;
        out.state.address_w = sampler.address_w;
        out.state.mip_lod_bias = sampler.mip_lod_bias;
        out.state.max_anisotropy = sampler.max_anisotropy;
        out.state.comparison_func = sampler.comparison_func;
        out.state.min_lod = sampler.min_lod;
        out.state.max_lod = sampler.max_lod;
        out.state.flags = sampler.flags;
        // D3D12_STATIC_BORDER_COLOR: transparent black, opaque black, opaque
        // white, and (SDK 26100) their UINT forms.
        const float one = 1.0f;
        u32 one_bits = 0;
        std::memcpy(&one_bits, &one, 4);
        switch (sampler.border_color) {
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK:
            out.state.border = {0, 0, 0, one_bits};
            break;
        case D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE:
            out.state.border = {one_bits, one_bits, one_bits, one_bits};
            break;
        case 3u:  // D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK_UINT
            out.state.border = {0u, 0u, 0u, 1u};
            out.state.flags |= 0x1u;
            break;
        case 4u:  // D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE_UINT
            out.state.border = {1u, 1u, 1u, 1u};
            out.state.flags |= 0x1u;
            break;
        default:
            out.state.border = {0, 0, 0, 0};
            break;
        }
        out.shader_register = sampler.shader_register;
        out.space = sampler.register_space;
        out.visibility = sampler.shader_visibility;
        layout->static_samplers.push_back(out);
    }
    return layout;
}

}  // namespace
#endif

std::shared_ptr<const RootLayout> root_layout_from_part(const u8* part, usize size, u32& error) {
#if VITREO_D3D12_ROOT_SIGNATURE_PARSER
    RootSignatureDesc desc{};
    error = parse_root_signature_part_for_device(part, size, desc);
    return error == S_OK ? make_root_layout(desc) : nullptr;
#else
    (void)part;
    (void)size;
    error = E_NOTIMPL;
    return nullptr;
#endif
}

void Frontend::create_root_signature(Marshaler& m, Device& device) {
    // CreateRootSignature(UINT nodeMask, const void *pBlobWithRootSignature,
    //     SIZE_T blobLengthInBytes, REFIID riid, void **ppvRootSignature).
    const u32 node_mask = m.arg32(1);
    const GuestAddr blob = m.arg_ptr(2);
    const u64 size = m.arg_ptr(3);
    const GuestAddr out = m.arg_ptr(5);
    if (out != 0) (void)write_pointer(out, 0);
    if (blob == 0 || size == 0 || out == 0 || node_mask > 1 ||
        size > 0x10000000ull) {
        m.set_return(refuse(E_INVALIDARG,
                            "CreateRootSignature: blob 0x%llx, size %llu, ppv 0x%llx, "
                            "nodeMask %u refused",
                            static_cast<unsigned long long>(blob),
                            static_cast<unsigned long long>(size),
                            static_cast<unsigned long long>(out), node_mask));
        return;
    }
    std::vector<u8> bytes(static_cast<usize>(size));
    if (m_memory.read_bytes(blob, bytes.data(), bytes.size()).is_err()) {
        m.set_return(refuse(E_INVALIDARG, "CreateRootSignature: the blob is unreadable"));
        return;
    }
#if VITREO_D3D12_ROOT_SIGNATURE_PARSER
    RootSignatureDesc desc{};
    u32 result =
        parse_root_signature_blob_for_device(bytes.data(), bytes.size(), desc);
    if (result == S_OK) result = validate_root_signature_for_device(desc);
    if (result != S_OK) {
        d3d12_diag("CreateRootSignature: blob refused 0x%08x", result);
        m.set_return(result);
        return;
    }
    // Measured (a05 pso "CreateRootSignature twice from one blob"): the
    // same blob gives the same object while one is alive.
    const u64 hash = fnv1a(bytes.data(), bytes.size());
    for (auto& [address, object] : m_objects) {
        if (object->kind != Kind::RootSignature) continue;
        auto& existing = static_cast<RootSignature&>(*object);
        if (existing.blob_hash == hash && existing.node_mask == node_mask &&
            existing.blob == bytes) {
            Guid iid{};
            const GuestAddr answer = read_guid(m.arg_ptr(4), iid)
                                         ? query_interface(existing, iid)
                                         : 0;
            (void)write_pointer(out, answer);
            m.set_return(answer != 0 ? S_OK : E_NOINTERFACE);
            return;
        }
    }
    auto root = std::make_unique<RootSignature>();
    root->device = device.address;
    root->node_mask = node_mask;
    root->blob = std::move(bytes);
    root->blob_hash = hash;
    root->layout = make_root_layout(desc);
    m.set_return(return_new_object(std::move(root), m.arg_ptr(4), out));
#else
    (void)device;
    unimplemented("ID3D12Device::CreateRootSignature",
                  "root signature parser not linked");
    m.set_return(E_NOTIMPL);
#endif
}

void Frontend::root_signature_method(Marshaler& m, RootSignature& root,
                                     usize slot) {
    (void)root;
    // ID3D12RootSignature adds nothing to ID3D12DeviceChild.
    unimplemented("ID3D12RootSignature", "slot");
    d3d12_diag("ID3D12RootSignature slot %zu", slot);
    m.set_return(E_NOTIMPL);
}

// =============================================================================
// Shaders
// =============================================================================

u32 Frontend::read_shader_bytes(GuestAddr bytecode_struct,
                                std::vector<u8>& out) {
    // D3D12_SHADER_BYTECODE { const void *pShaderBytecode; SIZE_T
    // BytecodeLength; }.
    out.clear();
    if (bytecode_struct == 0) return S_OK;
    const auto& l = layout::D3D12_SHADER_BYTECODE[m_is_64bit];
    GuestAddr pointer = 0;
    GuestAddr length = 0;
    if (!read_pointer(bytecode_struct + l.pShaderBytecode, pointer) ||
        !read_pointer(bytecode_struct + l.BytecodeLength, length)) {
        return refuse(E_INVALIDARG, "D3D12_SHADER_BYTECODE at 0x%llx is unreadable",
                      static_cast<unsigned long long>(bytecode_struct));
    }
    if (pointer == 0 || length == 0) return S_OK;  // no shader at this stage
    if (length > 0x4000000ull) {
        return refuse(E_INVALIDARG, "shader BytecodeLength %llu exceeds 64 MiB",
                      static_cast<unsigned long long>(length));
    }
    out.resize(static_cast<usize>(length));
    if (m_memory.read_bytes(pointer, out.data(), out.size()).is_err()) {
        out.clear();
        return refuse(E_INVALIDARG, "shader bytecode 0x%llx (%llu bytes) is unreadable",
                      static_cast<unsigned long long>(pointer),
                      static_cast<unsigned long long>(length));
    }
    if (::vitreo::graphics::dxil_container_present(out.data(), out.size())) {
        return lower_dxil(out);
    }
    return S_OK;
}

namespace {

/// Lowered DXIL programs by container digest: a pipeline reads each stage's
/// bytecode more than once (lower_shader_stages, stream output, the root
/// signature lookup), and the digest of a signed container names its
/// contents.
struct DxilMemo {
    std::mutex mutex;
    std::map<std::pair<std::array<u8, 16>, usize>, SharedBytes> lowered;
};

DxilMemo& dxil_memo() {
    static DxilMemo memo;
    return memo;
}

}  // namespace

u32 Frontend::lower_dxil(std::vector<u8>& bytes) {
    // Measured (d3d12_sm6_exec_probe "container", WARP12 and the RTX 4080):
    // a DXIL container whose digest is zero (unsigned), wrong, or that is
    // cut short is E_INVALIDARG -- not the E_FAIL of a DXBC hash mismatch.
    if (!::vitreo::graphics::dxbc_container_verified(bytes.data(), bytes.size())) {
        d3d12_diag("DXIL container is unsigned, truncated or its digest does not match");
        bytes.clear();
        return E_INVALIDARG;
    }
    std::pair<std::array<u8, 16>, usize> key;
    std::memcpy(key.first.data(), bytes.data() + 4, 16);
    key.second = bytes.size();
    DxilMemo& memo = dxil_memo();
    SharedBytes known;
    {
        std::lock_guard lock(memo.mutex);
        if (auto it = memo.lowered.find(key); it != memo.lowered.end()) known = it->second;
    }
    if (!known.empty()) {
        bytes = known;
        return S_OK;
    }
    ::vitreo::graphics::DxilToDxbcResult lowered = ::vitreo::graphics::dxil_to_dxbc(bytes.data(), bytes.size());
    if (!lowered.ok) {
        if (lowered.unimplemented) {
            unimplemented("CreatePipelineState (DXIL)", lowered.failure.c_str());
        } else {
            d3d12_diag("DXIL: %s", lowered.failure.c_str());
        }
        bytes.clear();
        return E_INVALIDARG;
    }
    // HLSL SM 6.6 WaveSize / SM 6.8 WaveSize ranges: a required wave size
    // outside [WaveLaneCountMin, WaveLaneCountMax] fails validation.
    if (lowered.wave_size_min != 0) {
        const u32 lanes = caps().simd_width;
        if (lanes == 0 || lanes < lowered.wave_size_min || lanes > lowered.wave_size_max) {
            d3d12_diag("DXIL: WaveSize %u..%u excludes the device's %u lanes", lowered.wave_size_min,
                       lowered.wave_size_max, lanes);
            bytes.clear();
            return E_INVALIDARG;
        }
    }
    bytes = std::move(lowered.container);
    known = SharedBytes(bytes, lowered.stored_container);
    std::lock_guard lock(memo.mutex);
    memo.lowered.emplace(key, std::move(known));
    return S_OK;
}

namespace {

/// The D3D name of a stage, for refusal reasons.
[[nodiscard]] const char* stage_label(::vitreo::graphics::ShaderStage stage) {
    switch (stage) {
    case ::vitreo::graphics::ShaderStage::Vertex: return "VS";
    case ::vitreo::graphics::ShaderStage::Fragment: return "PS";
    case ::vitreo::graphics::ShaderStage::Compute: return "CS";
    case ::vitreo::graphics::ShaderStage::Geometry: return "GS";
    case ::vitreo::graphics::ShaderStage::Hull: return "HS";
    case ::vitreo::graphics::ShaderStage::Domain: return "DS";
    case ::vitreo::graphics::ShaderStage::Mesh: return "MS";
    case ::vitreo::graphics::ShaderStage::Amplification: return "AS";
    }
    return "?";
}

/// Descriptor-table set of a DXBC register class (set 0 = b#, 1 = t#,
/// 2 = s#, 3 = u#).
[[nodiscard]] u32 set_of_class(::vitreo::graphics::DxbcRegisterClass cls) {
    switch (cls) {
    case ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer: return 0;
    case ::vitreo::graphics::DxbcRegisterClass::ShaderResource: return 1;
    case ::vitreo::graphics::DxbcRegisterClass::Sampler: return 2;
    default: return 3;
    }
}

/// D3D12_DESCRIPTOR_RANGE_TYPE of set @p set.
[[nodiscard]] u32 range_type_of_set(u32 set) {
    switch (set) {
    case 0: return D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    case 1: return D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    case 2: return D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    default: return D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    }
}

/// A bounded descriptor array longer than this reads the heap through a
/// window (CompiledShader::heap_window) rather than a per-draw copy.
constexpr u32 kHeapWindowMinArray = 128;

/// The descriptor-table slots of the float typed UAVs the translation
/// declared as uint images for their atomics
/// (DxbcToSpirvResult::typed_uav_uint_view_registers): bind_view puts an
/// R32_UINT view of the R32_FLOAT resource there. Heap-window ranges select
/// their alias in the shader.
void note_uint_view_uavs(CompiledShader& out,
                         const ::vitreo::graphics::DxbcToSpirvResult& spirv,
                         const ::vitreo::graphics::DxbcTranslationOptions& options) {
    out.uint_view_uavs.clear();
    out.buffer_view_ranges.clear();
    out.array_texture_ranges.clear();
    for (const auto& binding : spirv.bindings) {
        const u32 op = binding.declaration.opcode;
        if (binding.declaration.array_texture() &&
            !(options.heap_window.enabled &&
              binding.descriptor_set == options.heap_window.descriptor_set)) {
            out.array_texture_ranges.push_back(
                {binding.descriptor_set, binding.binding,
                 binding.descriptor_count == 0 ? ~0u : binding.descriptor_count});
        }
        const bool buffer_view =
            (binding.declaration.register_class ==
                 ::vitreo::graphics::DxbcRegisterClass::ShaderResource &&
             (op == 161u || op == 162u)) ||
            (binding.declaration.register_class ==
                 ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess &&
             (op == 157u || op == 158u));
        if (!buffer_view) continue;
        out.buffer_view_ranges.push_back(
            {binding.descriptor_set, binding.binding,
             binding.descriptor_count == 0 ? ~0u : binding.descriptor_count});
    }
    for (const u32 reg : spirv.typed_uav_uint_view_registers) {
        for (const auto& binding : spirv.bindings) {
            if (binding.declaration.register_class !=
                    ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess ||
                binding.declaration.range_id != reg) {
                continue;
            }
            if (options.heap_window.enabled &&
                binding.descriptor_set == options.heap_window.descriptor_set) {
                continue;
            }
            out.uint_view_uavs.push_back(
                {binding.descriptor_set, binding.binding,
                 std::max(1u, binding.descriptor_count)});
        }
    }
}

/// Descriptors an unbounded SM 5.1 array is given when its root-signature
/// range is unbounded too: the table the pipeline is compiled against is
/// fixed, and one past this reads a null descriptor.
constexpr u32 UNBOUNDED_ARRAY_SLOTS = 1024;

/// The descriptor-table translation of configure_descriptor_bindings:
/// shader model 5.1, and a shader model 5.0 shader that declares a sampler.
/// Its descriptor samplers need the sampler-state records, whose custom-
/// border flag routes a sample through the border twin (Metal has three
/// border colours; D3D12_SAMPLER_DESC::BorderColor is any RGBA, measured
/// d3d12_a03_descriptors_probe [samplers]). The flat model has push-block
/// biases only and no twins.
[[nodiscard]] bool table_translation(const ::vitreo::graphics::DxbcContainer& container) {
    if (container.is_sm51_plus()) return true;
    for (const auto& declaration : container.binding_declarations) {
        if (declaration.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler) {
            return true;
        }
    }
    return false;
}

/// A lowered geometry, hull, domain or capture stage binds flat only while
/// every resource fits that window. Shader model 5.1, another register space,
/// a texture, a sampler, or a register past the flat windows uses the same
/// descriptor-table translation as compile_shader.
[[nodiscard]] bool needs_descriptor_tables(
    const ::vitreo::graphics::DxbcContainer& container) {
    if (container.is_sm51_plus()) return true;
    for (const auto& declaration : container.binding_declarations) {
        if (declaration.space != 0 || declaration.unbounded()) return true;
        if (declaration.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler ||
            declaration.opcode == 88u || declaration.opcode == 156u) {
            return true;
        }
        if (declaration.register_class !=
            ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer) {
            return true;
        }
        if (declaration.upper >= ::vitreo::graphics::BACKEND_MAX_CONSTANT_BUFFER_SLOTS) {
            return true;
        }
    }
    return false;
}

/// The descriptor-table translation compile_shader uses: register remap,
/// sampler-state records, view sizes, constant-buffer limits and null flags.
/// A lowered stage calls this instead of building a second copy.
void configure_tiled_status(const ::vitreo::graphics::DxbcContainer& container,
                            CompiledShader& out,
                            ::vitreo::graphics::DxbcTranslationOptions& options,
                            u32 cbv_slot);

    // Resource binding tiers 2 and 3 (Learn, "Hardware Tiers": SRVs,
    // and at tier 3 CBVs and UAVs, in all descriptor tables per stage =
    // full heap): every unbounded t#, u# and b# array, and every one
    // longer than kHeapWindowMinArray, reads the shader-visible heap
    // itself (heap_window), so its draws copy nothing and no root
    // signature truncates it, whatever other ranges of the space it
    // has. The SM 6.6 heap-indexed arrays (space kDxbcResourceHeapSpace)
    // are one segment from heap slot 0.
[[nodiscard]] bool is_heap_window(const ::vitreo::graphics::DxbcBindingDeclaration& d,
                                  const RootLayout* root, bool sm51) {
        if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler) {
            return false;
        }
        if (d.space == ::vitreo::graphics::kDxbcResourceHeapSpace) return true;
        // The raytracing megakernel's reserved arrays (local root
        // views, companions) are per-dispatch copies.
        if (d.space == ::vitreo::graphics::kDxilRtSpace) return false;
        if (d.is_array() && (d.unbounded() || d.count() > kHeapWindowMinArray)) return true;
        // Every other t#, b# and u# a descriptor table
        // supplies reads the heap in place too, as a descriptor table is a
        // place in the heap (Learn, "Descriptor Tables"): a draw then binds
        // the table's offset, not a copy of each descriptor it names
        // (bind_stage's per-slot copies were most of the replay's time).
        // The mirror holds a typed buffer view as raw memory, so a
        // ByteAddressBuffer / StructuredBuffer reads its bytes and a
        // Buffer<T> decodes them (Replayer::resolve_heap_window_slot).
        // Shader model 5.1 operands name a range and an element, so a
        // single register is a one-element window; 5.0 operands do not.
        if (root == nullptr || !sm51) return false;
        const u32 range_type =
            d.register_class == ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer
                ? D3D12_DESCRIPTOR_RANGE_TYPE_CBV
            : d.register_class == ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess
                ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV
                : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        const u64 last = u64{d.lower} + d.count() - 1u;
        for (const auto& p : root->parameters) {
            if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) continue;
            for (const auto& r : p.ranges) {
                if (r.type != range_type || r.space != d.space || d.lower < r.base_register) {
                    continue;
                }
                const u64 end = r.count == 0xFFFFFFFFu ? ~u64{0} : u64{r.base_register} + r.count;
                if (last < end) return true;
            }
        }
        return false;
}

/// The table translation's heap windows (is_heap_window).
void bind_heap_windows(
    const RootLayout* root, CompiledShader& out,
    ::vitreo::graphics::DxbcTranslationOptions& options,
    const std::vector<const ::vitreo::graphics::DxbcBindingDeclaration*>& order, bool sm51) {
    std::vector<const ::vitreo::graphics::DxbcBindingDeclaration*> windows;
    for (const auto* d : order) {
        if (is_heap_window(*d, root, sm51)) windows.push_back(d);
    }
    u32 window_words = 1;  // word 0: the heap's descriptor count
    for (u32 k = 0; k < windows.size(); ++k) {
        const auto* d = windows[k];
        const bool direct = d->space == ::vitreo::graphics::kDxbcResourceHeapSpace;
        const bool wide = direct || d->unbounded() || d->count() > kHeapWindowMinArray;
        ArrayViews views{};
        views.type = d->register_class == ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess
                         ? DescriptorType::Uav
                     : d->register_class == ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer
                         ? DescriptorType::Cbv
                         : DescriptorType::Srv;
        // D3D10_SB_RESOURCE_DIMENSION: 1 is a typed buffer, every later one a
        // texture.
        if (d->dimension != 0) (d->dimension == 1 ? views.textures : views.buffers) = false;
        const u32 segment_count = wide ? ::vitreo::graphics::kDxbcUnboundedRange : d->count();
        ::vitreo::graphics::DxbcRegisterRemap entry{};
        entry.register_class = d->register_class;
        entry.space = d->space;
        entry.first_register = d->lower;
        // A long or unbounded array reads on past its range into the heap;
        // a bounded one names only its own registers (so two of them, or
        // two single registers, never claim each other's).
        entry.register_count = wide ? ::vitreo::graphics::kDescriptorHeapWindowLength
                                    : segment_count;
        entry.descriptor_set = ::vitreo::graphics::SPIRV_HEAP_WINDOW_DESCRIPTOR_SET;
        entry.first_slot = k;
        options.register_remap.push_back(entry);
        ::vitreo::graphics::DxbcTranslationOptions::DescriptorHeapWindow::Array array{};
        array.register_class = d->register_class;
        array.space = d->space;
        array.first_register = d->lower;
        if (direct) {
            array.segments.push_back(
                {0u, segment_count, window_words});
            out.heap_window.segments.push_back(
                {CompiledShader::HeapWindow::kHeapStart, 0u, window_words, segment_count});
            out.heap_window.segments.back().views = views;
            out.heap_window.segments.back().array_texture = d->array_texture();
            ++window_words;
        } else if (root != nullptr) {
            // Measured (d3d12_a22_heapwin_probe multi, WARP and an RTX
            // 4080 SUPER alike): element e is descriptor e of the table
            // range holding the array's base register, read on past
            // that range's end into the heap -- not the descriptor of
            // another range that names register base + e. Keep that path
            // for unbounded and large arrays. For a small bounded array,
            // replay and the shader share the declaration's finite reach.
            const u32 range_type = range_type_of_set(set_of_class(d->register_class));
            for (u32 index = 0; index < root->parameters.size(); ++index) {
                const auto& p = root->parameters[index];
                if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    continue;
                }
                for (const auto& r : p.ranges) {
                    if (r.type != range_type || r.space != d->space ||
                        d->lower < r.base_register ||
                        (r.count != 0xFFFFFFFFu &&
                         d->lower - r.base_register >= r.count)) {
                        continue;
                    }
                    const u64 in_table =
                        u64{r.table_offset} + (d->lower - r.base_register);
                    if (in_table > 0xFFFFFFFFull) continue;  // past any heap
                    array.segments.push_back(
                        {0u, segment_count, window_words});
                    out.heap_window.segments.push_back(
                        {index, static_cast<u32>(in_table), window_words, segment_count});
                    auto& segment = out.heap_window.segments.back();
                    segment.views = views;
                    segment.array_texture = d->array_texture();
                    segment.range_left = d->unbounded() ? ~0u : d->count();
                    if (r.count != 0xFFFFFFFFu) {
                        segment.range_left = std::min(segment.range_left,
                                                      r.count - (d->lower - r.base_register));
                    }
                    ++window_words;
                }
            }
        }
        options.heap_window.arrays.push_back(std::move(array));
        out.heap_window.present = true;
        if (views.type == DescriptorType::Uav) out.heap_window.writes = true;
    }
}

/// The table translation's runs: every range that is not a heap window.
/// False for two overlapping unbounded arrays of one class.
[[nodiscard]] bool bind_table_runs(
    const RootLayout* root, CompiledShader& out,
    ::vitreo::graphics::DxbcTranslationOptions& options,
    const std::vector<const ::vitreo::graphics::DxbcBindingDeclaration*>& order,
    std::array<u32, 4>& next_slot, const char* api, bool sm51) {
    std::array<u32, 4> unbounded_left{};
    for (const auto* d : order) {
        if (!is_heap_window(*d, root, sm51) && d->unbounded() &&
            d->register_class != ::vitreo::graphics::DxbcRegisterClass::Sampler) {
            ++unbounded_left[set_of_class(d->register_class)];
        }
    }
    struct UnboundedWindow {
        u32 space;
        u32 first;
        u32 count;
    };
    std::array<std::vector<UnboundedWindow>, 4> unbounded_windows;
    for (const auto* d : order) {
        const u32 set = set_of_class(d->register_class);
        if (is_heap_window(*d, root, sm51)) continue;
        u32 count = d->count();
        if (d->unbounded()) {
            // Learn, "Hardware Tiers": tier 2 shaders reach 2048
            // samplers per stage, the whole shader-visible sampler heap
            // (D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE).
            count = d->register_class ==
                            ::vitreo::graphics::DxbcRegisterClass::Sampler
                        ? D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE
                        : UNBOUNDED_ARRAY_SLOTS;
            // The root signature's range, when it bounds the array.
            if (root != nullptr) {
                for (const auto& p : root->parameters) {
                    if (p.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                        continue;
                    }
                    for (const auto& r : p.ranges) {
                        if (r.type == range_type_of_set(set) &&
                            r.space == d->space &&
                            r.base_register <= d->lower &&
                            r.count != 0xFFFFFFFFu &&
                            d->lower - r.base_register < r.count) {
                            count = r.count - (d->lower - r.base_register);
                        }
                    }
                }
            }
            const u64 begin = d->lower;
            const u64 end = begin + count;
            for (const auto& window : unbounded_windows[set]) {
                if (window.space != d->space) continue;
                // SamplerDescriptorHeap[] ranges (one per sampler type,
                // distinct lower bounds in the heap space, operands by
                // range ID) each read the whole sampler heap from slot
                // 0 (d3d12_replay_bindings.cpp), so they overlap by
                // design.
                if (d->space == ::vitreo::graphics::kDxbcSamplerHeapSpace) continue;
                const u64 w0 = window.first;
                const u64 w1 = w0 + window.count;
                if (w0 < end && begin < w1) {
                    unimplemented(api, "two unbounded arrays of one register "
                                       "class in one shader");
                    return false;
                }
            }
            unbounded_windows[set].push_back(
                UnboundedWindow{d->space, d->lower, count});
        }
        bool runtime = false;
        if (d->unbounded() &&
            d->register_class != ::vitreo::graphics::DxbcRegisterClass::Sampler) {
            --unbounded_left[set];
            // The last unbounded range of the class sits at the end of
            // the table, which is the one place a runtime array fits.
            // Never a b# array: the CBV table also holds the side
            // buffers after the runs, which a runtime array would
            // cover (Metal: "id set location ... minimum is ...").
            runtime = unbounded_left[set] == 0u &&
                      d->register_class !=
                          ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer;
        }
        ::vitreo::graphics::DxbcRegisterRemap entry{};
        entry.register_class = d->register_class;
        entry.space = d->space;
        entry.first_register = d->lower;
        entry.register_count =
            runtime ? ::vitreo::graphics::kDxbcUnboundedRange : count;
        entry.descriptor_set = set;
        entry.first_slot = next_slot[set];
        options.register_remap.push_back(entry);
        out.runs[set].push_back(
            CompiledShader::Run{d->space, d->lower, count, next_slot[set]});
        next_slot[set] += count;
    }
    return true;
}

/// The table translation's CBV-table side slots after the runs.
void bind_table_side_slots(const ::vitreo::graphics::DxbcContainer& container,
                           CompiledShader& out,
                           ::vitreo::graphics::DxbcTranslationOptions& options,
                           std::array<u32, 4>& next_slot, bool image_srv,
                           bool image_uav) {
    if (next_slot[2] != 0) {
        // MipLODBias, POINT-mip rounding, border colours and min/max
        // reduction of descriptor samplers: one record per real sampler
        // slot, in the CBV table's last slot. Twins bind at
        // next_slot[2] + binding, so the argument buffer is twice as
        // long (applied to sampler_slots after translation).
        options.sampler_state_buffer.enabled = true;
        options.sampler_state_buffer.descriptor_set = 0;
        options.sampler_state_buffer.binding = next_slot[0];
        options.border_twin_binding_base = next_slot[2];
        out.sampler_state_slot = next_slot[0];
        ++next_slot[0];
    }
    if (out.heap_window.present) {
        // The window's params words (limit, segment bases) and the
        // heap's side buffer: two more CBV-table slots (heap_window).
        options.heap_window.enabled = true;
        options.heap_window.descriptor_set =
            ::vitreo::graphics::SPIRV_HEAP_WINDOW_DESCRIPTOR_SET;
        options.heap_window.params_set = 0;
        options.heap_window.params_binding = next_slot[0];
        out.heap_window.params_slot = next_slot[0];
        ++next_slot[0];
        options.heap_window.side_set = 0;
        options.heap_window.side_binding = next_slot[0];
        out.heap_window.side_slot = next_slot[0];
        ++next_slot[0];
        if (::vitreo::graphics::dxbc_uses_tiled_status(container)) {
            // Tiled status of a window buffer element: the heap's
            // buffer residency records, by record id.
            options.heap_window.residency_set = 0;
            options.heap_window.residency_binding = next_slot[0];
            out.heap_window.residency_slot = next_slot[0];
            ++next_slot[0];
        }
    }
    // Learn (ByteAddressBuffer / StructuredBuffer): a read past the view
    // returns 0, a write is dropped, and bufinfo reports the view.
    // dxbc_parser.hpp: dcl_uav_raw 157, dcl_uav_structured 158,
    // dcl_resource_raw 161, dcl_resource_structured 162. The push-block
    // guard is refused for a descriptor-table translation, so the sizes
    // are one uint per table slot in the CBV table.
    bool raw_or_structured_srv = false;
    bool raw_or_structured_uav = false;
    for (const auto& declaration : out.declarations) {
        if (declaration.opcode == 161u || declaration.opcode == 162u) {
            raw_or_structured_srv = true;
        }
        if (declaration.opcode == 157u || declaration.opcode == 158u) {
            raw_or_structured_uav = true;
        }
    }
    if (raw_or_structured_srv || raw_or_structured_uav) {
        options.view_size_buffer.enabled = true;
        if (raw_or_structured_srv) {
            options.view_size_buffer.srv = true;
            options.view_size_buffer.srv_set = 0;
            options.view_size_buffer.srv_binding = next_slot[0];
            out.srv_view_size_slot = next_slot[0];
            ++next_slot[0];
        }
        if (raw_or_structured_uav) {
            options.view_size_buffer.uav = true;
            options.view_size_buffer.uav_set = 0;
            options.view_size_buffer.uav_binding = next_slot[0];
            out.uav_view_size_slot = next_slot[0];
            ++next_slot[0];
        }
    }
    // D3D11.3 7.5: a read past the bound constant buffer returns 0.
    // dxbc_parser.hpp dcl_constantbuffer is opcode 89.
    bool declares_cbv = false;
    for (const auto& declaration : out.declarations) {
        if (declaration.opcode == 89u &&
            declaration.register_class ==
                ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer) {
            declares_cbv = true;
        }
    }
    if (declares_cbv) {
        options.constant_buffer_limits.enabled = true;
        options.constant_buffer_limits.descriptor_set = 0;
        options.constant_buffer_limits.binding = next_slot[0];
        out.cbv_limit_slot = next_slot[0];
        out.cbv_limits = true;
        ++next_slot[0];
    }
    if (image_srv || image_uav) {
        options.null_descriptors.enabled = true;
        if (image_srv) {
            options.null_descriptors.srv = true;
            options.null_descriptors.srv_set = 0;
            options.null_descriptors.srv_binding = next_slot[0];
            out.srv_null_slot = next_slot[0];
            ++next_slot[0];
        }
        if (image_uav) {
            options.null_descriptors.uav = true;
            options.null_descriptors.uav_set = 0;
            options.null_descriptors.uav_binding = next_slot[0];
            out.uav_null_slot = next_slot[0];
            ++next_slot[0];
        }
    }
    // Learn (D3D12_BUFFER_SRV / D3D12_BUFFER_UAV): FirstElement is any
    // element. The push-block bias is refused for a descriptor table,
    // so the packed entry is one uint per table slot in the CBV table,
    // after the sampler-state, view-size, constant-buffer-limit and
    // null-flag slots. dcl_resource / dcl_uav_typed dimension 1 is a
    // buffer (dxbc_parser.hpp).
    bool typed_srv = false;
    bool typed_uav = false;
    for (const auto& declaration : out.declarations) {
        if (declaration.opcode == 88u && declaration.dimension == 1u) {
            typed_srv = true;
        }
        if (declaration.opcode == 156u && declaration.dimension == 1u) {
            typed_uav = true;
        }
    }
    if (typed_srv || typed_uav) {
        options.typed_buffer_bias_buffer.enabled = true;
        if (typed_srv) {
            options.typed_buffer_bias_buffer.srv = true;
            options.typed_buffer_bias_buffer.srv_set = 0;
            options.typed_buffer_bias_buffer.srv_binding = next_slot[0];
            out.srv_typed_bias_slot = next_slot[0];
            ++next_slot[0];
        }
        if (typed_uav) {
            options.typed_buffer_bias_buffer.uav = true;
            options.typed_buffer_bias_buffer.uav_set = 0;
            options.typed_buffer_bias_buffer.uav_binding = next_slot[0];
            out.uav_typed_bias_slot = next_slot[0];
            ++next_slot[0];
        }
    }
}

/// configure_descriptor_bindings for a descriptor-table translation. False
/// when the shader cannot be bound (E_INVALIDARG).
[[nodiscard]] bool configure_table_bindings(
    const ::vitreo::graphics::DxbcContainer& container, const RootLayout* root,
    CompiledShader& out, ::vitreo::graphics::DxbcTranslationOptions& options,
    const char* api, std::array<u32, 4>& next_slot, bool image_srv,
    bool image_uav) {
    // Shader model 5.1 (register spaces, descriptor arrays). Each
    // declared range takes the next slots of its class's table, bounded
    // ranges first. Windows allows several unbounded ranges of one class;
    // they differ in register space or base register, and each is its
    // own descriptor array (dxbc_to_spirv.hpp DxbcRegisterRemap).
    //
    // A runtime array occupies every slot from its binding through the
    // end of the table -- that is how the Metal argument buffer sizes
    // OpTypeRuntimeArray -- so a second one in the same set would be
    // laid over the first. Only the last unbounded non-sampler range of
    // a class is a runtime array. Every earlier unbounded range is a
    // sized array of the descriptors this table gives it. Samplers stay
    // sized even when the declaration is unbounded: the border twins
    // follow them in the same argument buffer.
    //
    // slot_of maps (space, register) to one slot and returns the first
    // run that covers the register. Two unbounded windows that overlap
    // in one space cannot both be bound, so that shader fails here
    // instead of aliasing the later range onto the earlier run.
    out.table_mode = true;
    std::vector<const ::vitreo::graphics::DxbcBindingDeclaration*> order;
    for (const auto& d : out.declarations) order.push_back(&d);
    std::stable_sort(order.begin(), order.end(),
                     [](const auto* a, const auto* b) {
                         return !a->unbounded() && b->unbounded();
                     });
    bind_heap_windows(root, out, options, order, container.is_sm51_plus());
    if (!bind_table_runs(root, out, options, order, next_slot, api, container.is_sm51_plus())) {
        return false;
    }
    bind_table_side_slots(container, out, options, next_slot, image_srv,
                          image_uav);
    return true;
}

/// configure_descriptor_bindings for a flat (push-block) translation.
void configure_flat_bindings(CompiledShader& out,
                             ::vitreo::graphics::DxbcTranslationOptions& options,
                             bool image_srv, bool image_uav) {
    // Raw and structured views carry their size in the push block's size
    // table (member 2), which the replay fills from each bound
    // descriptor: bufinfo reads it, and a load or store past the view
    // returns 0 / is dropped (Learn, ByteAddressBuffer /
    // StructuredBuffer).
    options.guard_buffer_bounds = true;
    // The same 7.5 rule, from the push block's per-register limits.
    // Shader model 5.0 names at most 15 cb# slots.
    options.guard_constant_buffers = true;
    // Learn (D3D12_BUFFER_SRV / D3D12_BUFFER_UAV): FirstElement is any
    // element. A non-table shader model 5.0 translation keeps the
    // push-block bias. A descriptor table uses typed_buffer_bias_buffer
    // instead, and refuses this option.
    options.typed_buffer_bias = true;
    // Shader model 5.0 names at most b0..b14, so bindings 15 and 16 are
    // free for the null flags. The argument buffer is widened to cover
    // them after translation.
    if (image_srv || image_uav) {
        options.null_descriptors.enabled = true;
        if (image_srv) {
            options.null_descriptors.srv = true;
            options.null_descriptors.srv_binding = 15;
            out.srv_null_slot = 15;
        }
        if (image_uav) {
            options.null_descriptors.uav = true;
            options.null_descriptors.uav_binding = 16;
            out.uav_null_slot = 16;
        }
    }
    // A typed buffer view read as raw memory (graphics::kTypedBufferRaw)
    // takes its address and format from the per-slot side buffer, as a
    // descriptor table does; the push block keeps the bias. Bindings
    // 17 and 18 follow the null flags.
    bool typed_srv = false;
    bool typed_uav = false;
    for (const auto& declaration : out.declarations) {
        typed_srv |= declaration.opcode == 88u && declaration.dimension == 1u;
        typed_uav |= declaration.opcode == 156u && declaration.dimension == 1u;
    }
    if (typed_srv || typed_uav) {
        options.typed_buffer_bias_buffer.enabled = true;
        if (typed_srv) {
            options.typed_buffer_bias_buffer.srv = true;
            options.typed_buffer_bias_buffer.srv_binding = 17;
            out.srv_typed_bias_slot = 17;
        }
        if (typed_uav) {
            options.typed_buffer_bias_buffer.uav = true;
            options.typed_buffer_bias_buffer.uav_binding = 18;
            out.uav_typed_bias_slot = 18;
        }
    }
}

/// configure_descriptor_bindings: the class-table widths of a table translation.
void record_table_widths(CompiledShader& out) {
    out.registers.cbv_slots = 0;
    out.registers.srv_slots = 0;
    out.registers.sampler_slots = 0;
    out.registers.uav_slots = 0;
    for (u32 set = 0; set < 4; ++set) {
        u32 width = 0;
        for (const auto& run : out.runs[set]) {
            width = std::max(width, run.first_slot + run.count);
        }
        if (set == 0) out.registers.cbv_slots = width;
        if (set == 1) out.registers.srv_slots = width;
        if (set == 2) out.registers.sampler_slots = width;
        if (set == 3) out.registers.uav_slots = width;
    }
}

/// The root CBVs, SRVs and UAVs the stage with visibility @p visibility sees
/// (DxbcTranslationOptions::root_descriptors): a parameter visible to all,
/// or to that stage.
void add_root_descriptors(const RootLayout* root, u32 visibility,
                          ::vitreo::graphics::DxbcTranslationOptions& options) {
    if (root == nullptr) return;
    for (const BindingParameter& p : root->parameters) {
        if (p.visibility != D3D12_SHADER_VISIBILITY_ALL && p.visibility != visibility) continue;
        ::vitreo::graphics::DxbcRootDescriptor d{};
        if (p.type == D3D12_ROOT_PARAMETER_TYPE_CBV) {
            d.register_class = ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer;
        } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_SRV) {
            d.register_class = ::vitreo::graphics::DxbcRegisterClass::ShaderResource;
        } else if (p.type == D3D12_ROOT_PARAMETER_TYPE_UAV) {
            d.register_class = ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess;
        } else {
            continue;
        }
        d.space = p.space;
        d.shader_register = p.shader_register;
        options.root_descriptors.push_back(d);
    }
}

u32 configure_descriptor_bindings(const ::vitreo::graphics::DxbcContainer& container,
                                  const RootLayout* root, CompiledShader& out,
                                  ::vitreo::graphics::DxbcTranslationOptions& options,
                                  const char* api) {
    std::array<u32, 4> next_slot{};
    bool image_srv = false;
    bool image_uav = false;
    for (const auto& declaration : out.declarations) {
        if (declaration.opcode == 88u) image_srv = true;
        if (declaration.opcode == 156u) image_uav = true;
    }
    if (table_translation(container)) {
        if (!configure_table_bindings(container, root, out, options, api, next_slot,
                                      image_srv, image_uav)) {
            return E_INVALIDARG;
        }
    } else {
        configure_flat_bindings(out, options, image_srv, image_uav);
    }
    // Class-table widths before the CBV side buffers (sampler state, view
    // sizes, limits, null flags). finish_register_counts extends b# to
    // cover those slots.
    if (out.table_mode) {
        record_table_widths(out);
    }
    configure_tiled_status(container, out, options,
                           out.table_mode ? next_slot[0] : 17u);
    return S_OK;
}

void configure_tiled_status(const ::vitreo::graphics::DxbcContainer& container,
                            CompiledShader& out,
                            ::vitreo::graphics::DxbcTranslationOptions& options,
                            u32 cbv_slot) {
    // Tiled resources tier 2 (DxbcTranslationOptions::tiled_status), only
    // for a shader that uses a status instruction. The SRV table grows
    // [t# | t# companions | u# companions], the sampler table gets a block
    // of status twins after the real samplers (and, for a descriptor table,
    // their border twins), and the CBV table two residency-record slots
    // (b0..b14, then the 5.0 null flags at 15 and 16, so 17 and 18).
    if (!::vitreo::graphics::dxbc_uses_tiled_status(container)) return;
    u32 srv_width = 0;
    u32 sampler_width = 0;
    u32 uav_width = 0;
    if (out.table_mode) {
        srv_width = out.registers.srv_slots;
        sampler_width = out.registers.sampler_slots;
        uav_width = out.registers.uav_slots;
    } else {
        for (const auto& d : out.declarations) {
            if (d.space != 0) continue;
            if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::ShaderResource) {
                srv_width = std::max(srv_width, d.upper + 1u);
            } else if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler) {
                sampler_width = std::max(sampler_width, d.upper + 1u);
            }
        }
        uav_width = UAV_TABLE_SLOTS;
    }
    out.tiled_status = true;
    out.srv_companion_base = srv_width;
    out.uav_companion_base = 2u * srv_width;
    out.status_sampler_count = sampler_width;
    out.status_sampler_base = out.table_mode ? 2u * sampler_width : sampler_width;
    out.srv_residency_slot = cbv_slot;
    out.uav_residency_slot = cbv_slot + 1u;
    auto& t = options.tiled_status;
    t.enabled = true;
    t.srv_companion_base = out.srv_companion_base;
    t.uav_companion_base = out.uav_companion_base;
    t.status_sampler_base = out.status_sampler_base;
    t.srv_residency = true;
    t.srv_residency_set = 0;
    t.srv_residency_binding = out.srv_residency_slot;
    t.uav_residency = true;
    t.uav_residency_set = 0;
    t.uav_residency_binding = out.uav_residency_slot;
    // The declared shape of each texture slot: a companion slot binds a
    // texture of it (dcl_resource 88 / dcl_uav_typed 156, dimension per
    // D3D10_SB_RESOURCE_DIMENSION).
    out.srv_slot_dimension.assign(srv_width, 0u);
    out.uav_slot_dimension.assign(uav_width, 0u);
    for (const auto& d : out.declarations) {
        const bool srv = d.opcode == 88u &&
            d.register_class == ::vitreo::graphics::DxbcRegisterClass::ShaderResource;
        const bool uav = d.opcode == 156u &&
            d.register_class == ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess;
        if (!srv && !uav) continue;
        const u32 set = srv ? 1u : 3u;
        std::vector<u8>& dims = srv ? out.srv_slot_dimension : out.uav_slot_dimension;
        const u64 count = d.unbounded() ? UNBOUNDED_ARRAY_SLOTS
                                        : static_cast<u64>(d.upper) - d.lower + 1u;
        for (u64 k = 0; k < count; ++k) {
            const u32 slot = out.slot_of(set, d.space, d.lower + static_cast<u32>(k));
            if (slot < dims.size()) dims[slot] = static_cast<u8>(d.dimension);
        }
    }
}

void finish_tiled_status_counts(CompiledShader& out) {
    if (!out.tiled_status) return;
    out.registers.srv_slots = std::max(
        out.registers.srv_slots,
        out.uav_companion_base + static_cast<u32>(out.uav_slot_dimension.size()));
    out.registers.sampler_slots = std::max(
        out.registers.sampler_slots,
        out.status_sampler_base + out.status_sampler_count);
    out.registers.cbv_slots =
        std::max(out.registers.cbv_slots, out.uav_residency_slot + 1u);
}

/// The SRV slots declared as acceleration structures (table mode: the
/// DXIL lowering is the only producer).
void mark_acceleration_structure_slots(CompiledShader& out) {
    out.srv_slot_acceleration.assign(out.registers.srv_slots, 0u);
    out.rt_reserved.clear();
    // Bounded acceleration-structure ranges in declaration order: their
    // companions sit at t(kRtCompanionBase + ...) in that order, one element
    // per element (dxil_lower_rt.inc add_rq_companions, the megakernel's).
    struct AsRange {
        u32 first_slot;
        u32 count;
    };
    std::vector<AsRange> as_ranges;
    for (const auto& d : out.declarations) {
        if (d.opcode != ::vitreo::graphics::dxbc_vitreo_ext::kOpDclAccelerationStructure) continue;
        const u64 count = d.unbounded() ? UNBOUNDED_ARRAY_SLOTS
                                        : static_cast<u64>(d.upper) - d.lower + 1u;
        for (u64 k = 0; k < count; ++k) {
            const u32 slot = out.slot_of(1u, d.space, d.lower + static_cast<u32>(k));
            if (slot < out.srv_slot_acceleration.size()) out.srv_slot_acceleration[slot] = 1u;
        }
        if (!d.unbounded()) {
            as_ranges.push_back({out.slot_of(1u, d.space, d.lower), static_cast<u32>(count)});
        }
    }
    for (const auto& d : out.declarations) {
        if (d.space != ::vitreo::graphics::kDxilRtSpace) continue;
        const u32 set = set_of_class(d.register_class);
        const u32 count = d.unbounded() ? 0u : d.upper - d.lower + 1u;
        CompiledShader::RtReserved r{set, out.slot_of(set, d.space, d.lower), 0, 0, count};
        if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer &&
            d.lower < ::vitreo::graphics::kRtLocalViewBase) {
            r.what = 4;  // the DispatchRays constants
        } else if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler) {
            r.what = 8;
            r.as_slot = d.lower - ::vitreo::graphics::kRtLocalSamplerBase;
        } else if (d.lower >= ::vitreo::graphics::kRtLocalViewBase) {
            r.what = 6;
            r.as_slot = (d.lower - ::vitreo::graphics::kRtLocalViewBase) / ::vitreo::graphics::kRtLocalViewSlots;
        } else if (set == 1u && d.lower < 4) {
            r.what = d.lower;  // a shader table
        } else if (set == 1u && d.lower == ::vitreo::graphics::kRtTranslationRegister) {
            r.what = 7;
        } else if (set == 1u && d.lower >= ::vitreo::graphics::kRtCompanionBase) {
            u32 at = ::vitreo::graphics::kRtCompanionBase;
            bool found = false;
            for (const AsRange& range : as_ranges) {
                if (at == d.lower) {
                    r.what = 5;
                    r.as_slot = range.first_slot;
                    r.count = range.count;
                    found = true;
                    break;
                }
                at += range.count;
            }
            if (!found) continue;
        } else {
            continue;
        }
        out.rt_reserved.push_back(r);
    }
}

/// What the vertex program reads through its draw's record
/// (DxbcTranslationOptions::vertex_direct).
void note_vertex_record(CompiledShader& out, const ::vitreo::graphics::DxbcToSpirvResult& spirv) {
    for (const auto& stream : spirv.vertex_direct_streams) {
        out.vertex_record.streams.push_back({stream.slot, stream.offset, stream.bytes});
    }
    const auto& segments = out.heap_window.segments;
    for (const auto& view : spirv.vertex_direct_views) {
        const auto segment = std::find_if(segments.begin(), segments.end(), [&](const auto& s) {
            return s.base_word == view.base_word;
        });
        out.vertex_record.views.push_back({static_cast<u32>(segment - segments.begin()),
                                           view.element, typed_class_index(view.texture_class)});
    }
}

/// The slots of a descriptor-table translation's CBV table: its constant
/// buffers, then the side buffers the draw binds.
[[nodiscard]] u32 table_cbv_width(const CompiledShader& out) {
    u32 width = 0;
    const auto reach = [&](u32 slot) {
        if (slot != ~0u) width = std::max(width, slot + 1u);
    };
    for (const auto& run : out.runs[0]) width = std::max(width, run.first_slot + run.count);
    for (const u32 slot : {out.sampler_state_slot, out.srv_view_size_slot, out.uav_view_size_slot,
                           out.cbv_limit_slot, out.srv_null_slot, out.uav_null_slot,
                           out.srv_typed_bias_slot, out.uav_typed_bias_slot}) {
        reach(slot);
    }
    if (out.heap_window.present) {
        reach(out.heap_window.params_slot);
        reach(out.heap_window.side_slot);
        reach(out.heap_window.residency_slot);
    }
    if (out.tiled_status) reach(out.uav_residency_slot);
    return width;
}

void finish_register_counts(CompiledShader& out,
                            const ::vitreo::graphics::DxbcToSpirvResult& spirv,
                            const ::vitreo::graphics::DxbcTranslationOptions& options) {
    if (out.table_mode) {
        out.registers.cbv_slots = table_cbv_width(out);
        if (out.heap_window.present) {
            out.heap_window.regions = {spirv.heap_window_aux, spirv.heap_window_uint_alias,
                                       spirv.heap_window_array_views};
            if (spirv.direct_heap_indices_known) {
                out.heap_window.direct_indices = spirv.direct_heap_indices;
            } else {
                out.heap_window.direct_indices.reset();
            }
            for (auto& segment : out.heap_window.segments) {
                const auto proof = std::find_if(spirv.table_heap_offset_proofs.begin(),
                    spirv.table_heap_offset_proofs.end(), [&](const auto& use) {
                        return segment.base_word == use.base_word;
                    });
                if (proof != spirv.table_heap_offset_proofs.end()) {
                    segment.literal_offsets = proof->offsets;
                    segment.residue_mask = proof->residue_mask;
                    segment.upper_bound = proof->upper_bound;
                    segment.largest_literal = proof->largest_literal;
                }
            }
        }
        if (options.sampler_state_buffer.enabled &&
            out.registers.sampler_slots != 0u) {
            out.registers.sampler_slots *= 2u;
        }
        finish_tiled_status_counts(out);
        mark_acceleration_structure_slots(out);
        return;
    }
    out.registers.cbv_slots = register_high_water(spirv.cbuffer_bindings);
    if (out.srv_null_slot != ~0u) {
        out.registers.cbv_slots =
            std::max(out.registers.cbv_slots, out.srv_null_slot + 1u);
    }
    if (out.uav_null_slot != ~0u) {
        out.registers.cbv_slots =
            std::max(out.registers.cbv_slots, out.uav_null_slot + 1u);
    }
    for (const u32 slot : {out.srv_typed_bias_slot, out.uav_typed_bias_slot}) {
        if (slot != ~0u) {
            out.registers.cbv_slots =
                std::max(out.registers.cbv_slots, slot + 1u);
        }
    }
    out.registers.srv_slots = register_high_water(spirv.texture_bindings);
    out.registers.sampler_slots = register_high_water(spirv.sampler_bindings);
    out.registers.uav_slots = UAV_TABLE_SLOTS;
    if (out.tiled_status &&
        (out.registers.srv_slots > out.srv_companion_base ||
         out.registers.sampler_slots > out.status_sampler_base)) {
        // A register past the declarations would share a companion's slot.
        unimplemented("ID3D12Device::Create*PipelineState",
                      "tiled status with an undeclared t# or s# register");
    }
    finish_tiled_status_counts(out);
}

/// Leaves out the CBV-table slots of the side buffers the translated program
/// declares but does not read (DxbcToSpirvResult::side_buffer_reads): the
/// replay then neither fills nor binds them for a draw. Once the MSL is
/// compiled, whose argument buffer still names them. The program is bound with
/// other translations of it too, which read the same buffers, but for one: the
/// vertex record (DxbcTranslationOptions::vertex_direct) replaces typed loads
/// that the others make.
void drop_unread_side_slots(CompiledShader& out,
                            const ::vitreo::graphics::DxbcToSpirvResult& spirv,
                            const ::vitreo::graphics::DxbcTranslationOptions& options) {
    if (!out.table_mode) return;
    const auto& reads = spirv.side_buffer_reads;
    const bool typed_srv_elsewhere = options.vertex_direct &&
        std::any_of(out.declarations.begin(), out.declarations.end(), [&](const auto& d) {
            return d.opcode == 88u && d.dimension == 1u &&
                   out.slot_of(1u, d.space, d.lower) != ~0u;
        });
    const auto keep = [](u32& slot, bool read) {
        if (!read) slot = ~0u;
    };
    keep(out.srv_view_size_slot, reads.srv_view_sizes);
    keep(out.uav_view_size_slot, reads.uav_view_sizes);
    keep(out.cbv_limit_slot, reads.cbv_limits);
    keep(out.srv_null_slot, reads.srv_null);
    keep(out.uav_null_slot, reads.uav_null);
    keep(out.srv_typed_bias_slot, reads.srv_typed_bias || typed_srv_elsewhere);
    keep(out.uav_typed_bias_slot, reads.uav_typed_bias);
    out.registers.cbv_slots = table_cbv_width(out);
}

void argument_buffer_options(const CompiledShader& shader,
                             ::vitreo::graphics::MslCompileOptions& msl) {
    msl.argument_buffers = true;
    const auto index = [](u32 set) {
        return ::vitreo::graphics::BACKEND_DESCRIPTOR_TABLE_BUFFER_BASE + set;
    };
    msl.argument_buffer_sets[0] = {shader.registers.cbv_slots, index(0),
                                   ::vitreo::graphics::MslDescriptorClass::Buffer};
    msl.argument_buffer_sets[1] = {shader.registers.srv_slots, index(1),
                                   ::vitreo::graphics::MslDescriptorClass::Texture};
    msl.argument_buffer_sets[2] = {shader.registers.sampler_slots, index(2),
                                   ::vitreo::graphics::MslDescriptorClass::Sampler};
    msl.argument_buffer_sets[3] = {shader.registers.uav_slots, index(3),
                                   ::vitreo::graphics::MslDescriptorClass::Texture};
    if (shader.heap_window.present) {
        msl.heap_window.enabled = true;
        msl.heap_window.descriptor_set =
            ::vitreo::graphics::SPIRV_HEAP_WINDOW_DESCRIPTOR_SET;
        msl.heap_window.metal_buffer_index =
            index(::vitreo::graphics::BACKEND_DESCRIPTOR_SET_HEAP_WINDOW);
    }
}

/// Argument-buffer compilation leaves descriptor set 4 discrete, so
/// SPIRV-Cross numbers those buffers from zero. The draw already binds them
/// at the flat expansion window (or the vertex capture index). Rewrite only
/// the kernel parameter's `[[buffer(n)]]`.
void retarget_expansion_buffer(std::string& msl, const char* name, u32 index) {
    const std::string key = std::string(name) + " [[buffer(";
    for (usize at = 0; (at = msl.find(key, at)) != std::string::npos;) {
        const usize number = at + key.size();
        const usize end = msl.find(')', number);
        if (end == std::string::npos) return;
        msl.replace(number, end - number, std::to_string(index));
        at = number;
    }
}

void retarget_lowered_buffers(std::string& msl, bool vertex_capture) {
    if (vertex_capture) {
        retarget_expansion_buffer(
            msl, "vitreo_gs_in", ::vitreo::graphics::BACKEND_VERTEX_CAPTURE_BUFFER_INDEX);
        return;
    }
    constexpr unsigned base = ::vitreo::graphics::BACKEND_GS_EXPANSION_BUFFER_BASE;
    const std::pair<const char*, u32> buffers[] = {
        {"vitreo_gs_in", 0},
        {"vitreo_gs_out", 1},
        {"vitreo_gs_counter", 2},
        {"vitreo_gs_index", 3},
        {"vitreo_hs_in", 0},
        {"vitreo_hs_cp_out", 1},
        {"vitreo_tess_control", 2},
        {"vitreo_hs_index", 3},
        {"vitreo_hs_pc_out", 4},
        {"vitreo_hs_tess_factors", 5},
        {"vitreo_ds_points", 0},
        {"vitreo_ds_records", 3},
    };
    for (const auto& buffer : buffers) {
        retarget_expansion_buffer(msl, buffer.first, base + buffer.second);
    }
}

/// Scalar fragment inputs of a raster-emulated pixel shader with pass C's
/// edge data as varyings: a float4 / int4 per user input register (v#,
/// clip / cull distances; the translator declares whole registers), three
/// copies of each GetAttributeAtVertex register, the SV_Barycentrics
/// weights, and the edge data's 6 int4 -- counted as a quad's 7 whatever
/// the primitive, so a pixel shader translated again for the primitive a
/// geometry or domain shader turns out to rasterize keeps its choice.
[[nodiscard]] u32 raster_fragment_components(const ::vitreo::graphics::DxbcContainer& ps,
                                             const ::vitreo::graphics::DxbcToSpirvResult& spirv) {
    u32 registers = 0;
    u32 scalars = 0;
    for (const auto& input : ps.input_signature) {
        const u32 sv = input.system_value_type;
        // Scalar rasterizer inputs take a component each (measured on the
        // M4 Pro: 31 float4 inputs and the UAV leader's [[sample_id]] are
        // "125 varying components"): SV_RenderTargetArrayIndex,
        // SV_ViewportArrayIndex, SV_PrimitiveID, SV_IsFrontFace,
        // SV_SampleIndex.
        if (sv == 4u || sv == 5u || sv == 7u || sv == 9u || sv == 10u) ++scalars;
        if (input.register_num >= 32 ||
            !(sv == 0 || sv == D3D_NAME_CLIP_DISTANCE || sv == D3D_NAME_CULL_DISTANCE)) {
            continue;
        }
        registers |= 1u << input.register_num;
    }
    // The once-per-pixel UAV gate reads [[sample_id]]; the edge buffer
    // [[primitive_id]] (counted here whichever way the edges go).
    if (::vitreo::graphics::dxbc_writes_memory(ps)) ++scalars;
    if (std::none_of(ps.input_signature.begin(), ps.input_signature.end(),
                     [](const ::vitreo::graphics::DxbcSignatureElement& e) { return e.system_value_type == 7u; })) {
        ++scalars;
    }
    u32 components = 4u * static_cast<u32>(std::popcount(registers)) + scalars;
    components += 12u * static_cast<u32>(std::popcount(spirv.per_vertex_inputs));
    components += 4u * static_cast<u32>(std::popcount(spirv.raster_barycentrics));
    components += 4u * (::vitreo::graphics::kRasterEmulationLocations + 1u);
    return components;
}

}  // namespace

u32 Frontend::compile_shader(std::vector<u8> bytecode,
                             ::vitreo::graphics::ShaderStage stage, CompiledShader& out,
                             const char* api, const RootLayout* root,
                             u32 visibility_stage,
                             const LogicOpVariant* logic,
                             const ShaderVariantOptions* variant,
                             const ::vitreo::graphics::RasterEmulationOptions* raster,
                             const ::vitreo::graphics::MeshStageLayout* mesh,
                             u32 mesh_payload_words) {
    out = CompiledShader{};
    if (bytecode.empty()) return S_OK;  // no shader at this stage
    out.bytecode = bytecode;
    if (fourcc_present(bytecode, "DXIL")) {
        // read_shader_bytes lowers DXIL to SM 5.1 (lower_dxil); a DXIL
        // container reaching here came by another route.
        unimplemented(api, "DXIL that was not lowered");
        return E_INVALIDARG;
    }
    ::vitreo::graphics::DxbcTranslationOptions options{};
    options.view_id = build_scratch().view_id;
    // SV_CullDistance of a vertex shader: the draw culls through a vertex
    // capture (PipelineState::vertex_cull), or a later stage reads it.
    options.vertex_cull_distances_culled_by_caller = true;
    if (stage == ::vitreo::graphics::ShaderStage::Fragment) {
        options.pixel_primitive_split = build_scratch().primitive_split;
    }
    // Measured (a05 pso "CS: bytecode truncated to 64 bytes"): a container
    // shorter than its TotalSize, or no container at all, is E_INVALIDARG;
    // ("CS: corrupted checksum") a whole one whose hash does not match is
    // E_FAIL.
    u32 total_size = 0;
    if (bytecode.size() >= 32) {
        std::memcpy(&total_size, bytecode.data() + 24, 4);
    }
    if (bytecode.size() < 32 ||
        std::memcmp(bytecode.data(), "DXBC", 4) != 0 ||
        total_size > bytecode.size()) {
        d3d12_diag("%s: %s: not a whole DXBC container (%zu bytes, TotalSize %u)", api,
                   stage_label(stage), bytecode.size(), total_size);
        return E_INVALIDARG;
    }
    if (!::vitreo::graphics::dxbc_container_verified(bytecode.data(),
                                           bytecode.size())) {
        d3d12_diag("%s: %s: DXBC container hash mismatch", api, stage_label(stage));
        return E_FAIL;
    }
    const auto container =
        ::vitreo::graphics::parse_dxbc(bytecode.data(), bytecode.size());
    // A mesh / amplification shader is a lowered compute program whose VXMS
    // chunk names the stage (graphics/shaders/mesh_stage.hpp).
    const bool mesh_stage = stage == ::vitreo::graphics::ShaderStage::Mesh ||
                            stage == ::vitreo::graphics::ShaderStage::Amplification;
    const u32 mesh_kind = stage == ::vitreo::graphics::ShaderStage::Mesh
                              ? ::vitreo::graphics::DxbcMeshState::Mesh
                              : ::vitreo::graphics::DxbcMeshState::Amplification;
    if (!container.valid() || !container.is_sm4_plus() ||
        (mesh_stage ? container.stage != ::vitreo::graphics::ShaderStage::Compute ||
                          container.mesh.kind != mesh_kind
                    : container.stage != stage || container.mesh.kind != 0)) {
        d3d12_diag("%s: %s bytecode is not a DXBC shader of the stage (parsed %s, "
                   "SM4+ %d, its stage %s, mesh kind %u)",
                   api, stage_label(stage), container.valid() ? "valid" : "invalid",
                   container.is_sm4_plus() ? 1 : 0, stage_label(container.stage),
                   static_cast<unsigned>(container.mesh.kind));
        return E_INVALIDARG;
    }
    out.set_declarations(container.binding_declarations);
    out.cb_values.assign(out.declarations.size(), 0u);
    for (usize index = 0; index < out.declarations.size(); ++index) {
        const auto& d = out.declarations[index];
        if (d.register_class != ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer ||
            d.name.empty()) {
            continue;
        }
        for (const auto& cb : container.constant_buffers) {
            if (cb.name != d.name) continue;
            u32 end = 0;
            for (const auto& v : cb.variables) end = std::max(end, v.offset + v.size);
            out.cb_values[index] = (end + 3u) / 4u;
        }
    }
    if (logic != nullptr && logic->targets != 0 &&
        stage == ::vitreo::graphics::ShaderStage::Fragment) {
        options.logic_op = logic->op;
        options.logic_op_per_target = logic->per_target;
        options.logic_ops = logic->ops;
        options.logic_op_targets = logic->targets;
        options.logic_op_component_masks = logic->component_masks;
    }
    if (variant != nullptr) {
        options.count_pixel_invocations =
            variant->count_pixel_invocations &&
            stage == ::vitreo::graphics::ShaderStage::Fragment;
        options.primitive_id_varying =
            variant->primitive_id_varying &&
            stage == ::vitreo::graphics::ShaderStage::Fragment;
        options.line_barycentrics = variant->line_barycentrics &&
                                    stage == ::vitreo::graphics::ShaderStage::Fragment;
        if (variant->capture_rasterized &&
            stage == ::vitreo::graphics::ShaderStage::Vertex) {
            options.capture_rasterized_vertex_outputs = true;
            options.capture_draw_relative = true;
        }
        options.vertex_input_unpack_uint1010102 =
            variant->vertex_input_unpack_uint1010102;
        options.vertex_input_component_types =
            variant->vertex_input_component_types;
        if (stage == ::vitreo::graphics::ShaderStage::Vertex) {
            options.vertex_pulling = variant->vertex_pulling;
            options.vertex_pull = variant->vertex_pull;
            // The window has a texture for each typed view that can have one.
            options.vertex_direct = variant->vertex_direct &&
                                    switches::d3d12::d3d12_window_typed_textures.enabled();
            options.vertex_cull_corner_vertices =
                variant->vertex_cull_corner_vertices;
            options.vertex_cull_prove_instance = variant->vertex_cull_prove_instance;
            options.vertex_cull_share_peers = variant->vertex_cull_share_peers;
            options.vertex_cull_pad_peers = variant->vertex_cull_pad_peers;
            options.vertex_cull_own_position = variant->vertex_cull_own_position;
            options.vertex_cull_instance_prepass = variant->vertex_cull_instance_prepass;
            options.vertex_cull_instance_args = variant->vertex_cull_instance_args;
            options.vertex_cull_original_start = variant->vertex_cull_original_start;
            options.vertex_cull_instance_flags = variant->vertex_cull_instance_flags;
            options.vertex_cull_private_distances = variant->vertex_cull_private_distances;
            options.vertex_cull_index_pass = variant->vertex_cull_index_pass;
            options.vertex_cull_decode_draw = variant->vertex_cull_decode_draw;
        }
    }
    // Root descriptors take no out-of-bounds guard (DirectX-Specs: their
    // out-of-bounds behaviour is undefined).
    add_root_descriptors(root, visibility_stage, options);
    if (u32 error = configure_descriptor_bindings(container, root, out, options,
                                                  api);
        error != S_OK) {
        return error;
    }
    // Learn (Rasterizer Order Views): a pixel shader's RasterizerOrdered*
    // UAVs are ordered per pixel in primitive order -- Metal raster order
    // group 0 (OPTIONS::ROVsSupported, from the backend).
    options.rasterizer_ordered_views = caps().rovs;
    if (raster != nullptr && stage == ::vitreo::graphics::ShaderStage::Fragment &&
        raster->mode != ::vitreo::graphics::RasterEmulationMode::Off) {
        // Target-independent / conservative rasterization: the pixel shader
        // decides coverage from pass C's flat edge functions, and Metal draws
        // three triangles for each D3D one (SV_PrimitiveID).
        options.raster_emulation = *raster;
        options.line_quad_primitive_divisor =
            ::vitreo::graphics::kRasterTrianglesPerPrimitive;
    }
    options.mesh_layout = mesh;
    options.uavs_in_every_stage = true;  // D3D12: UAVs in all stages
    options.typed_uav_uint_views = true;  // Replayer::bind_view
    options.uav_texture_bounds_in_hardware = m_backend.texture_bounds_match_d3d();
    auto spirv = ::vitreo::graphics::translate_dxbc_to_spirv(container, options);
    if (spirv.valid() && options.raster_emulation.mode != ::vitreo::graphics::RasterEmulationMode::Off) {
        const u32 components = raster_fragment_components(container, spirv);
        const u32 edge_components = 4u * (::vitreo::graphics::kRasterEmulationLocations + 1u);
        if (components - edge_components > ::vitreo::graphics::kMaxFragmentInputComponents) {
            unimplemented(api, "conservative / target-independent rasterization of a "
                               "pixel shader whose own inputs exceed Metal's 124 "
                               "fragment input components");
            return E_INVALIDARG;
        }
        if (!options.raster_emulation.edges_in_buffer &&
            components > ::vitreo::graphics::kMaxFragmentInputComponents) {
            // The edge data does not fit beside the shader's own inputs: it
            // is read from the edge buffer instead.
            options.raster_emulation.edges_in_buffer = true;
            spirv = ::vitreo::graphics::translate_dxbc_to_spirv(container, options);
        }
    }
    out.raster_edges_in_buffer = options.raster_emulation.edges_in_buffer;
    if (!spirv.valid()) {
        const std::string why = std::string(stage_label(stage)) +
                                " DXBC->SPIR-V: " +
                                (spirv.failure.empty() ? "no reason given" : spirv.failure);
        if (spirv.invalid_program) {
            // The program is one the spec calls invalid.
            return refuse(E_INVALIDARG, "%s: %s", api, why.c_str());
        }
        unimplemented(api, why.c_str());
        return E_INVALIDARG;
    }
    note_uint_view_uavs(out, spirv, options);
    note_vertex_record(out, spirv);
    if (variant != nullptr && variant->capture_registers != nullptr) {
        *variant->capture_registers = spirv.captures_vertex_outputs
                                          ? spirv.capture_registers
                                          : std::vector<u32>{};
    }
    if (variant != nullptr && variant->vertex_cull_instance_invariant != nullptr) {
        *variant->vertex_cull_instance_invariant = spirv.vertex_cull_instance_invariant;
    }
    if (variant != nullptr && variant->vertex_cull_peers_emitted != nullptr) {
        *variant->vertex_cull_peers_emitted = spirv.vertex_cull_peers_emitted;
    }
    finish_register_counts(out, spirv, options);
    out.input_interpolation = spirv.pixel_input_interpolation;
    out.per_vertex_inputs = spirv.per_vertex_inputs;
    out.reads_primitive_id = spirv.reads_primitive_id;
    out.raster_barycentrics = spirv.raster_barycentrics;
    // Learn (CreateUnorderedAccessView): the counter is the UAV descriptor's
    // counter resource, placed at CounterOffsetInBytes. The draw binds it.
    out.uav_counter_registers = spirv.uav_counter_registers;
    out.uav_counter_spaces = spirv.uav_counter_spaces;
    out.typed_uav_atomics = spirv.uses_typed_uav_atomics;
    ::vitreo::graphics::MslCompileOptions msl{};
    argument_buffer_options(out, msl);
    // The logic-op variant reads each target through framebuffer fetch.
    msl.framebuffer_fetch = options.logic_op_targets != 0;
    // The cull index pass runs with rasterization off, which Metal allows
    // only for a vertex function that returns nothing.
    if (variant != nullptr && (variant->vertex_cull_index_pass || variant->vertex_cull_instance_prepass) &&
        stage == ::vitreo::graphics::ShaderStage::Vertex) {
        msl.disable_rasterization = true;
    }
    if (variant != nullptr && stage == ::vitreo::graphics::ShaderStage::Fragment) {
        msl.fragment_output_mask = variant->color_output_mask;
        msl.single_sample = variant->single_sample;
        if (variant->dual_source_blending) {
            auto sources = ::vitreo::graphics::apply_d3d_blend_sources(spirv.spirv);
            if (!sources.valid()) {
                unimplemented(api, sources.failure.c_str());
                return E_INVALIDARG;
            }
            spirv.spirv = std::move(sources.words);
        }
    }
    if (spirv.uses_typed_uav_atomics && msl.msl_version < 30100u) {
        // SPIRV-Cross lowers typed UAV atomics natively only from MSL 3.1
        // (see D3D11's raise_msl_version_for_typed_uav_atomics).
        msl.msl_version = 30100u;
    }
    // Precise ops stay on the isolated helpers. The file-scope contraction
    // pragma is not applied: it disabled FMAs for every op in the shader.
    msl.precise_without_helpers = true;
    msl.fp_contract_off = false;
    msl.gpu_division = true;
    for (const auto& binding : spirv.bindings) {
        if (binding.declaration.rasterizer_ordered) {
            msl.raster_ordered_bindings.emplace_back(binding.descriptor_set,
                                                     binding.binding);
            if (spirv.heap_window_uint_alias &&
                binding.descriptor_set == options.heap_window.descriptor_set &&
                std::find(spirv.typed_uav_uint_view_registers.begin(),
                          spirv.typed_uav_uint_view_registers.end(),
                          binding.declaration.range_id) != spirv.typed_uav_uint_view_registers.end()) {
                msl.raster_ordered_bindings.emplace_back(
                    binding.descriptor_set,
                    ::vitreo::graphics::kDescriptorHeapWindowUintAliasBinding + binding.binding);
            }
        }
    }
    if (mesh_stage) {
        msl.mesh_stage = mesh;
        msl.mesh_payload_words = mesh_payload_words;
    }
    const auto compiled = ::vitreo::graphics::compile_spirv_to_msl(
        spirv.spirv.data(), spirv.spirv.size(), stage, msl);
    if (!compiled.valid()) {
        // A SPIR-V module the translator made that MSL cannot express.
        const std::string why =
            std::string(stage_label(stage)) + " SPIR-V->MSL: " +
            (compiled.failure.empty() ? "SPIRV-Cross produced no MSL" : compiled.failure);
        unimplemented(api, why.c_str());
        return E_INVALIDARG;
    }
    drop_unread_side_slots(out, spirv, options);
    out.present = true;
    std::string text = compiled.msl_text();
    // Argument-buffer compilation numbers the discrete capture buffer from
    // zero; the draw binds it at the vertex capture index.
    if (options.capture_rasterized_vertex_outputs) {
        retarget_lowered_buffers(text, /*vertex_capture=*/true);
        out.msl = std::move(text);
    } else {
        out.msl = SharedText(std::move(text), compiled.stored_msl);
    }
    out.threads_x = compiled.workgroup_size_x;
    out.threads_y = compiled.workgroup_size_y;
    out.threads_z = compiled.workgroup_size_z;
    // D3D11.3 3.1.3.1 / 22.3.2 / 22.19.2, as the D3D11 frontend applies them:
    // without refactoringAllowed, or with precise, the Safe math mode.
    const auto contract = ::vitreo::graphics::dxbc_math_contract(container);
    out.math_mode = contract.requires_safe_math()
                        ? ::vitreo::graphics::BackendMathMode::Safe
                        : ::vitreo::graphics::BackendMathMode::Relaxed;
    // Every rasterized position is [[invariant]]
    // (dxbc_to_spirv_signature.cpp): passes over the same geometry with
    // different shaders agree bit for bit, as on D3D.
    out.preserve_invariance = true;
    for (const auto& input : container.input_signature) {
        CompiledShader::Input in{};
        in.semantic = input.semantic_name;
        in.semantic_index = input.semantic_index;
        in.register_num = input.register_num;
        in.component_type = input.component_type;
        in.system_value = input.system_value_type;
        out.inputs.push_back(std::move(in));
    }
    for (const auto& output : container.output_signature) {
        if (output.system_value_type == 4u) out.writes_layer = true;
    }
    if (stage == ::vitreo::graphics::ShaderStage::Fragment) {
        for (const auto& output : container.output_signature) {
            if (semantic_equal(output.semantic_name, "SV_Target") &&
                output.semantic_index < 8) {
                out.target_mask |= 1u << output.semantic_index;
            }
        }
    }
    return S_OK;
}

bool Frontend::ShaderKey::same(const ShaderKey& other) const {
    return stage == other.stage && capture == other.capture &&
           general_vertex == other.general_vertex &&
           visibility == other.visibility && view_id == other.view_id && bytecode.copy() == other.bytecode.copy() &&
           primitive_split == other.primitive_split && fragment == other.fragment &&
           (root == other.root || (root && other.root && *root == *other.root));
}

u64 Frontend::ShaderKey::hash() const {
    // What the hash leaves out, same() compares.
    const std::array<u64, 5> words{reinterpret_cast<uintptr_t>(bytecode.copy()),
                                   static_cast<u64>(stage) | u64{capture} << 32 |
                                       u64{general_vertex} << 33,
                                   visibility,
                                   view_id, fragment.color_output_mask};
    return fnv1a(words.data(), sizeof(words));
}

std::shared_ptr<const Frontend::SharedShader> Frontend::SharedShaders::find(
    u64 hash, const ShaderKey& key) {
    const auto bucket = buckets.find(hash);
    if (bucket == buckets.end()) return nullptr;
    for (const auto& entry : bucket->second) {
        if (auto live = entry.lock(); live && live->key.same(key)) return live;
    }
    return nullptr;
}

u32 Frontend::SharedShaders::share(ShaderKey key, ShaderRef& out,
                                   const std::function<u32(CompiledShader&)>& translate) {
    const u64 hash = key.hash();
    const auto hold = [&out](std::shared_ptr<const SharedShader> record) {
        const CompiledShader* shader = &record->shader;
        out = std::shared_ptr<const CompiledShader>(std::move(record), shader);
    };
    {
        std::lock_guard lock(mutex);
        if (auto live = find(hash, key)) {
            hold(std::move(live));
            return S_OK;
        }
    }
    auto made = std::make_shared<SharedShader>();
    if (u32 error = translate(made->shader); error != S_OK) return error;
    made->key = std::move(key);
    // Another thread may have translated the same shader meanwhile: its
    // record is the one kept.
    std::lock_guard lock(mutex);
    if (auto live = find(hash, made->key)) {
        hold(std::move(live));
        return S_OK;
    }
    buckets[hash].push_back(made);
    hold(std::move(made));
    if (++inserts % 1024u == 0) {
        for (auto b = buckets.begin(); b != buckets.end();) {
            std::erase_if(b->second, [](const auto& weak) { return weak.expired(); });
            b = b->second.empty() ? buckets.erase(b) : std::next(b);
        }
    }
    return S_OK;
}

u32 Frontend::shared_shader(std::vector<u8> bytecode,
                            ::vitreo::graphics::ShaderStage stage, ShaderRef& out,
                            const char* api,
                            const std::shared_ptr<const RootLayout>& root,
                            u32 visibility_stage, const FragmentOptions* fragment,
                            bool general_vertex) {
    out = ShaderRef{};
    if (bytecode.empty()) return S_OK;  // no shader at this stage
    ShaderKey key{};
    key.stage = stage;
    key.visibility = visibility_stage;
    key.view_id = build_scratch().view_id;
    if (stage == ::vitreo::graphics::ShaderStage::Fragment) {
        key.primitive_split = build_scratch().primitive_split;
    }
    ShaderVariantOptions variant{};
    const bool vertex = stage == ::vitreo::graphics::ShaderStage::Vertex;
    key.general_vertex = vertex && general_vertex;
    variant.vertex_direct = vertex && !general_vertex;
    if (fragment != nullptr) {
        key.fragment = *fragment;
        variant.primitive_id_varying = fragment->primitive_id_varying;
        variant.line_barycentrics = fragment->line_barycentrics;
        variant.dual_source_blending = fragment->dual_source_blending;
        variant.single_sample = fragment->single_sample;
        variant.color_output_mask = fragment->color_output_mask;
    }
    key.bytecode = bytecode;
    key.root = root;
    return m_shared_shaders.share(std::move(key), out, [&](CompiledShader& shader) {
        return compile_shader(std::move(bytecode), stage, shader, api, root.get(),
                              visibility_stage, fragment != nullptr ? &fragment->logic : nullptr,
                              fragment != nullptr || vertex ? &variant : nullptr);
    });
}

// =============================================================================
// Pipeline state objects
// =============================================================================

namespace {

void read_blend(Frontend& f, GuestAddr at, GraphicsState& state) {
    const auto value = [&f](GuestAddr from) {
        return static_cast<u8>(std::min(f.read_u32(from), 0xFFu));
    };
    const auto& l = layout::D3D12_BLEND_DESC[f.m_is_64bit];
    const auto& rt = layout::D3D12_RENDER_TARGET_BLEND_DESC[f.m_is_64bit];
    state.alpha_to_coverage = f.read_u32(at + l.AlphaToCoverageEnable) != 0;
    state.independent_blend = f.read_u32(at + l.IndependentBlendEnable) != 0;
    for (u32 index = 0; index < 8; ++index) {
        const GuestAddr target = at + l.RenderTarget + index * rt.size;
        RenderTargetBlend& b = state.blend[index];
        b.blend_enable = f.read_u32(target + rt.BlendEnable) != 0;
        b.logic_op_enable = f.read_u32(target + rt.LogicOpEnable) != 0;
        b.src_blend = value(target + rt.SrcBlend);
        b.dest_blend = value(target + rt.DestBlend);
        b.blend_op = value(target + rt.BlendOp);
        b.src_blend_alpha = value(target + rt.SrcBlendAlpha);
        b.dest_blend_alpha = value(target + rt.DestBlendAlpha);
        b.blend_op_alpha = value(target + rt.BlendOpAlpha);
        b.logic_op = value(target + rt.LogicOp);
        const auto mask = f.m_memory.read_u8(target + rt.RenderTargetWriteMask);
        b.write_mask = mask.is_ok() ? mask.value() : u8{0};
    }
}

void read_rasterizer(Frontend& f, GuestAddr at, GraphicsState& state) {
    const auto& l = layout::D3D12_RASTERIZER_DESC[f.m_is_64bit];
    state.fill_mode = f.read_u32(at + l.FillMode);
    state.cull_mode = f.read_u32(at + l.CullMode);
    state.front_ccw = f.read_u32(at + l.FrontCounterClockwise) != 0;
    state.depth_bias =
        static_cast<float>(static_cast<i32>(f.read_u32(at + l.DepthBias)));
    state.depth_bias_clamp = f.read_f32(at + l.DepthBiasClamp);
    state.slope_scaled_depth_bias = f.read_f32(at + l.SlopeScaledDepthBias);
    state.depth_clip = f.read_u32(at + l.DepthClipEnable) != 0;
    state.multisample = f.read_u32(at + l.MultisampleEnable) != 0;
    state.antialiased_line = f.read_u32(at + l.AntialiasedLineEnable) != 0;
    state.forced_sample_count = f.read_u32(at + l.ForcedSampleCount);
    state.conservative = f.read_u32(at + l.ConservativeRaster);
}

/// The rasterizer rows of a PSO description every device refuses
/// (E_INVALIDARG), checked before the pixel shader is translated.
[[nodiscard]] bool raster_state_valid(const GraphicsState& state,
                                      u32 conservative_tier, bool pixel_shader) {
    // Measured (d3d12_a31_raster_probe "pso" rows, WARP and an RTX 4080
    // SUPER alike): ConservativeRaster is OFF or ON, and ON is SOLID
    // triangles only ("the only valid Fill Mode for Conservative
    // Rasterization is D3D11_FILL_SOLID"; lines and points are undefined);
    // a tier-0 device refuses it. Lines and points are refused only with a
    // pixel shader: with none the pipeline is accepted, with or without a
    // depth-stencil format (measured, d3d12_a66_c6_probe "pso crnops cr
    // lines / points [depth]" S_OK, "pso crnops cr lines ps" E_INVALIDARG).
    if (state.conservative > D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON) {
        return false;
    }
    if (state.conservative == D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON &&
        (conservative_tier == 0 ||
         state.fill_mode != D3D12_FILL_MODE_SOLID ||
         (pixel_shader &&
          (state.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ||
           state.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT)))) {
        return false;
    }
    // D3D11.3 3.5.6.1 / 3.5.6.4: ForcedSampleCount is one of the standard
    // patterns 0, 1, 4, 8, 16 (2 is not one, measured); with a forced count
    // no depth-stencil view may be bound (measured: a DSVFormat is refused
    // whether depth is enabled or not), and above 1 the render targets are
    // single-sample (measured: a 4x target is refused). Every accepted
    // combination rasterizes through the emulation (raster_emulation_for).
    const u32 forced = state.forced_sample_count;
    if ((forced != 0 && forced != 1 && forced != 4 && forced != 8 &&
         forced != 16) ||
        (forced != 0 && state.dsv_format != DXGI_FORMAT_UNKNOWN) ||
        (forced > 1 && state.sample_count > 1)) {
        return false;
    }
    return true;
}

/// D3D11.3 3.5.6 / ConservativeRasterization.md, as the PSO describes it:
/// which emulation draws it (Off: ordinary rasterization). ForcedSampleCount
/// N > 1 -- over single-sample targets or none -- and 1 over multisampled
/// targets are target-independent; 0, and 1 over one sample, are ordinary.
/// finish_graphics_pipeline refuses the descriptions no device accepts.
/// No colour output: NumRenderTargets 0, or every format below it UNKNOWN
/// (measured, d3d12_a05 "NumRenderTargets 1, RTVFormats[0] UNKNOWN": S_OK;
/// a pixel shader writing SV_Target0 needs the count, d3d12_a66_c6_probe's
/// UAV-only pipelines are built so), as UAV-only rendering draws.
[[nodiscard]] bool no_color_formats(const GraphicsState& g) {
    for (u32 index = 0; index < g.num_render_targets && index < 8; ++index) {
        if (g.rtv_formats[index] != DXGI_FORMAT_UNKNOWN) return false;
    }
    return true;
}

/// The SV_Target locations the pipeline has a colour attachment for: below
/// NumRenderTargets with a format. A pixel shader's other SV_Target writes
/// have no target and are discarded (Windows accepts them, a72 pso; a72
/// draw: the bound targets keep exactly what the shader wrote to them, an
/// unbound output changes nothing), so its MSL does not write them.
[[nodiscard]] u32 color_output_mask(const GraphicsState& g) {
    u32 mask = 0;
    for (u32 index = 0; index < g.num_render_targets && index < 8; ++index) {
        if (g.rtv_formats[index] != DXGI_FORMAT_UNKNOWN) mask |= 1u << index;
    }
    return mask;
}

/// One sample a pixel, at its centre (ProgrammableSamplePositionsTier is
/// NOT_SUPPORTED, so nothing moves it), and only pixels whose centre is
/// covered.
[[nodiscard]] bool single_sample(const GraphicsState& g) {
    return g.sample_count <= 1 && g.forced_sample_count <= 1 && g.conservative == 0;
}

[[nodiscard]] bool dual_source_blending(const GraphicsState& g) {
    return (color_output_mask(g) & 1u) != 0 &&
           uses_second_blend_source(g.blend[0]);
}

[[nodiscard]] u32 validate_dual_source_blending(const GraphicsState& state,
                                                const char* api) {
    const u32 targets = color_output_mask(state);
    const usize blend_descs = state.independent_blend ? state.blend.size() : 1;
    for (usize index = 0; index < blend_descs; ++index) {
        const auto& blend = state.blend[index];
        if (!uses_second_blend_source(blend)) continue;
        // D3D11.3 17.6 and the D3D12 PSO oracle: a second blend source
        // may be configured only for RT0, even for an unused descriptor.
        // When active, the pass may have no other colour attachments.
        if (index != 0 ||
            ((targets & ~1u) != 0 &&
             ((targets & 1u) != 0 || !state.independent_blend))) {
            return refuse(E_INVALIDARG, "%s: SRC1 blending requires RT0 only", api);
        }
        if ((blend.blend_op >= D3D12_BLEND_OP_MIN &&
             (second_blend_source(blend.src_blend) ||
              second_blend_source(blend.dest_blend))) ||
            (blend.blend_op_alpha >= D3D12_BLEND_OP_MIN &&
             (second_blend_source(blend.src_blend_alpha) ||
              second_blend_source(blend.dest_blend_alpha)))) {
            return refuse(E_INVALIDARG, "%s: SRC1 blend factors require ADD, SUBTRACT or REVSUBTRACT", api);
        }
    }
    return S_OK;
}

/// What pass C draws for a primitive of @p vertices vertices under @p mode
/// (raster_emulation_types.hpp RasterPrimitive), and a Quad line's width:
///   - a triangle, its three edges;
///   - a point, the width-1 square (D3D11.3 3.4.6, 15.14.2: always as if
///     MultisampleEnable);
///   - a line with MultisampleEnable (LINE_RASTERIZATION_MODE_QUADRILATERAL_
///     WIDE / _NARROW), the 1.4- / 1.0-wide rectangle (3.4.5, 15.14.1);
///   - an aliased or alpha-antialiased line (MultisampleEnable false), the
///     aliased diamond rule with every sample hit (15.14.1: these
///     algorithms are "sample-pattern agnostic"; the alpha-based coverage
///     is the implementation's, 3.4.4).
/// Conservative rasterization never sees a line or point: the runtime
/// refuses a pipeline whose rasterized primitive is one, from the input
/// assembler, a geometry shader or a domain shader alike (measured,
/// d3d12_a66_c6_probe "pso lines cr", "pso bary cr gs lines", "pso bary cr
/// ds isolines": E_INVALIDARG), so a line here is target-independent.
[[nodiscard]] ::vitreo::graphics::RasterPrimitive raster_primitive_for(
    const GraphicsState& g, ::vitreo::graphics::RasterEmulationMode mode, u32 vertices,
    float& line_width) {
    (void)mode;
    line_width = 1.0f;
    if (vertices >= 3) return ::vitreo::graphics::RasterPrimitive::Triangle;
    if (vertices == 1) return ::vitreo::graphics::RasterPrimitive::Quad;
    if (g.multisample) {
        line_width = g.narrow_quad_line ? 1.0f : 1.4f;
        return ::vitreo::graphics::RasterPrimitive::Quad;
    }
    return ::vitreo::graphics::RasterPrimitive::AliasedLine;
}

[[nodiscard]] ::vitreo::graphics::RasterEmulationOptions raster_emulation_for(
    const GraphicsState& g) {
    ::vitreo::graphics::RasterEmulationOptions r{};
    if (g.conservative == D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON) {
        r.mode = ::vitreo::graphics::RasterEmulationMode::Conservative;
        r.samples = g.forced_sample_count != 0 ? g.forced_sample_count
                                               : std::max(g.sample_count, 1u);
        r.sample_mask = g.sample_mask;
    } else if (g.forced_sample_count > 1 ||
               (g.forced_sample_count == 1 && g.sample_count > 1)) {
        r.mode = ::vitreo::graphics::RasterEmulationMode::TargetIndependent;
        r.samples = g.forced_sample_count;
    } else if (g.forced_sample_count == 0 && g.sample_count > 1 &&
               no_color_formats(g) &&
               g.dsv_format == DXGI_FORMAT_UNKNOWN) {
        // UAV-only rendering at SampleDesc.Count N rasterizes the N-sample
        // standard pattern (measured: d3d12_a31_raster_probe `tir_uav
        // samples=N forced=0` rows equal the forced=N rows on both oracles;
        // OPTIONS19 SupportedSampleCountsWithNoOutputs 0x1F on WARP).
        r.mode = ::vitreo::graphics::RasterEmulationMode::TargetIndependent;
        r.samples = g.sample_count;
    }
    return r;
}

void read_depth_stencil(Frontend& f, GuestAddr at, bool desc1,
                        GraphicsState& state) {
    const auto& l = layout::D3D12_DEPTH_STENCIL_DESC1[f.m_is_64bit];
    static_assert(layout::D3D12_DEPTH_STENCIL_DESC[1].BackFace_StencilFunc ==
                  layout::D3D12_DEPTH_STENCIL_DESC1[1].BackFace_StencilFunc);
    state.depth_enable = f.read_u32(at + l.DepthEnable) != 0;
    state.depth_write_mask = f.read_u32(at + l.DepthWriteMask);
    state.depth_func = f.read_u32(at + l.DepthFunc);
    state.stencil_enable = f.read_u32(at + l.StencilEnable) != 0;
    const auto read_mask = f.m_memory.read_u8(at + l.StencilReadMask);
    const auto write_mask = f.m_memory.read_u8(at + l.StencilWriteMask);
    state.stencil_read_mask = read_mask.is_ok() ? read_mask.value() : 0;
    state.stencil_write_mask = write_mask.is_ok() ? write_mask.value() : 0;
    state.front = {f.read_u32(at + l.FrontFace_StencilFailOp),
                   f.read_u32(at + l.FrontFace_StencilDepthFailOp),
                   f.read_u32(at + l.FrontFace_StencilPassOp),
                   f.read_u32(at + l.FrontFace_StencilFunc)};
    state.back = {f.read_u32(at + l.BackFace_StencilFailOp),
                  f.read_u32(at + l.BackFace_StencilDepthFailOp),
                  f.read_u32(at + l.BackFace_StencilPassOp),
                  f.read_u32(at + l.BackFace_StencilFunc)};
    state.depth_bounds_test =
        desc1 && f.read_u32(at + l.DepthBoundsTestEnable) != 0;
}

}  // namespace

namespace {

// D3D12_LINE_RASTERIZATION_MODE (Windows SDK 10.0.26100.0 um/d3d12.h; not in
// the mingw-w64 header the constants are generated from).
constexpr u32 D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED = 1;
constexpr u32 D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE = 2;
constexpr u32 D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW = 3;

/// The D3DX12 / runtime defaults a pipeline state stream starts from
/// (d3dx12_pipeline_state_stream.h CD3DX12_PIPELINE_STATE_STREAM_PARSE_HELPER:
/// CD3DX12_BLEND_DESC(D3D12_DEFAULT), SampleMask UINT_MAX,
/// CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT), CD3DX12_DEPTH_STENCIL_DESC1
/// (D3D12_DEFAULT), SampleDesc {1, 0}).
void default_graphics_state(GraphicsState& state) {
    state = GraphicsState{};
    for (RenderTargetBlend& b : state.blend) {
        b.src_blend = D3D12_BLEND_ONE;
        b.dest_blend = D3D12_BLEND_ZERO;
        b.blend_op = D3D12_BLEND_OP_ADD;
        b.src_blend_alpha = D3D12_BLEND_ONE;
        b.dest_blend_alpha = D3D12_BLEND_ZERO;
        b.blend_op_alpha = D3D12_BLEND_OP_ADD;
        b.logic_op = D3D12_LOGIC_OP_NOOP;
        b.write_mask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    state.sample_mask = 0xFFFFFFFFu;
    state.fill_mode = D3D12_FILL_MODE_SOLID;
    state.cull_mode = D3D12_CULL_MODE_BACK;
    state.depth_clip = true;
    state.depth_enable = true;
    state.depth_write_mask = D3D12_DEPTH_WRITE_MASK_ALL;
    state.depth_func = D3D12_COMPARISON_FUNC_LESS;
    state.stencil_read_mask = 0xFF;
    state.stencil_write_mask = 0xFF;
    state.front = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                   D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    state.back = state.front;
    state.sample_count = 1;
}

}  // namespace

bool Frontend::shader_present(GuestAddr bytecode_struct) {
    const auto& l = layout::D3D12_SHADER_BYTECODE[m_is_64bit];
    GuestAddr pointer = 0;
    GuestAddr length = 0;
    (void)read_pointer(bytecode_struct + l.pShaderBytecode, pointer);
    (void)read_pointer(bytecode_struct + l.BytecodeLength, length);
    return pointer != 0 && length != 0;
}

u32 Frontend::read_input_layout(Marshaler& m, GuestAddr elements,
                                u32 element_count, GraphicsState& state) {
    const auto& il = layout::D3D12_INPUT_ELEMENT_DESC[m_is_64bit];
    if (element_count != 0 && elements == 0) {
        return refuse(E_INVALIDARG, "input layout: NumElements %u with NULL pInputElementDescs",
                      element_count);
    }
    std::vector<InputElement> layout;
    layout.reserve(std::min(element_count, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT));
    for (u32 index = 0; index < element_count; ++index) {
        const GuestAddr at = elements + index * il.size;
        InputElement element{};
        GuestAddr name = 0;
        (void)read_pointer(at + il.SemanticName, name);
        const auto semantic = m.read_ansi_string(name, 256);
        if (name == 0 || !semantic.is_ok()) {
            return refuse(E_INVALIDARG, "input layout: element %u has %s SemanticName", index,
                          name == 0 ? "a NULL" : "an unreadable");
        }
        element.semantic = semantic.value();
        element.semantic_index = read_u32(at + il.SemanticIndex);
        element.format = read_u32(at + il.Format);
        element.input_slot = read_u32(at + il.InputSlot);
        element.aligned_offset = read_u32(at + il.AlignedByteOffset);
        element.slot_class = read_u32(at + il.InputSlotClass);
        element.step_rate = read_u32(at + il.InstanceDataStepRate);
        layout.push_back(std::move(element));
    }
    state.input_layout.set(std::move(layout));
    return S_OK;
}

bool Frontend::root_covers(const RootLayout& root, const CompiledShader& shader,
                           u32 visibility) {
    // Measured (a05 pso "root signature with 2 of the 4 UAVs", "without the
    // b0 the shaders read", "root constants b0 x1 (shader reads 4)"): every
    // register a shader declares is bound by a root parameter (or static
    // sampler) visible to its stage, and root constants hold the whole
    // constant buffer the shader declares.
    const auto visible = [visibility](u32 v) {
        return visibility == D3D12_SHADER_VISIBILITY_ALL ||
               v == D3D12_SHADER_VISIBILITY_ALL || v == visibility;
    };
    for (usize decl = 0; decl < shader.declarations.size(); ++decl) {
        const auto& d = shader.declarations[decl];
        // Vitreo's own raytracing bindings (an acceleration structure's
        // blob view): no root parameter supplies them.
        if (d.space == ::vitreo::graphics::kDxilRtSpace) continue;
        // SM 6.6 dynamic resources (graphics::kDxbcResourceHeapSpace): the
        // heap itself, which the root signature makes reachable by its
        // D3D12_ROOT_SIGNATURE_FLAG_*_HEAP_DIRECTLY_INDEXED flags rather
        // than by a range (Learn, D3D12_ROOT_SIGNATURE_FLAGS; HLSL SM 6.6
        // dynamic resources: a shader that indexes a heap needs the flag).
        if (d.space == ::vitreo::graphics::kDxbcResourceHeapSpace ||
            d.space == ::vitreo::graphics::kDxbcSamplerHeapSpace) {
            const bool sampler =
                d.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler;
            if (sampler != (d.space == ::vitreo::graphics::kDxbcSamplerHeapSpace)) {
                d3d12_diag("heap-indexed declaration in the other heap's space");
                return false;
            }
            const u32 flag =
                sampler ? D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED
                        : D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
            if ((root.flags & flag) == 0) {
                d3d12_diag("root signature lacks %s for a heap-indexed shader",
                           sampler ? "SAMPLER_HEAP_DIRECTLY_INDEXED"
                                   : "CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED");
                return false;
            }
            continue;
        }
        u32 range_type = 0;
        u32 root_type = ~0u;
        switch (d.register_class) {
        case ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer:
            range_type = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
            root_type = D3D12_ROOT_PARAMETER_TYPE_CBV;
            break;
        case ::vitreo::graphics::DxbcRegisterClass::ShaderResource:
            range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            root_type = D3D12_ROOT_PARAMETER_TYPE_SRV;
            break;
        case ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess:
            range_type = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            root_type = D3D12_ROOT_PARAMETER_TYPE_UAV;
            break;
        case ::vitreo::graphics::DxbcRegisterClass::Sampler:
            range_type = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            break;
        }
        const u32 last = d.unbounded() ? d.lower : d.upper;
        for (u32 reg = d.lower; reg <= last; ++reg) {
            bool covered = false;
            for (const auto& p : root.parameters) {
                if (!visible(p.visibility)) continue;
                if (p.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                    for (const auto& r : p.ranges) {
                        covered = covered ||
                                  (r.type == range_type && r.space == d.space &&
                                   reg >= r.base_register &&
                                   (r.count == 0xFFFFFFFFu ||
                                    reg - r.base_register < r.count));
                    }
                } else if (p.space == d.space && p.shader_register == reg) {
                    if (p.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
                        d.register_class ==
                            ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer) {
                        // The values the constant buffer's variables span
                        // (RDEF): a cbuffer of one uint takes 1, a float4 4.
                        if (decl < shader.cb_values.size() &&
                            p.num_32bit_values < shader.cb_values[decl]) {
                            d3d12_diag("root constants hold %u values, the "
                                       "constant buffer %u",
                                       p.num_32bit_values, shader.cb_values[decl]);
                            return false;
                        }
                        covered = true;
                    } else if (p.type == root_type) {
                        covered = true;
                    }
                }
            }
            if (d.register_class == ::vitreo::graphics::DxbcRegisterClass::Sampler) {
                for (const auto& s : root.static_samplers) {
                    covered = covered || (visible(s.visibility) &&
                                          s.space == d.space &&
                                          s.shader_register == reg);
                }
            }
            if (!covered) {
                d3d12_diag("root signature does not bind class %u space %u "
                           "register %u",
                           static_cast<unsigned>(d.register_class), d.space, reg);
                return false;
            }
        }
    }
    return true;
}

u32 Frontend::accept_stream_output(const PipelineSource& src,
                                      PipelineState& pso, const char* api) {
    // Learn (D3D12_STREAM_OUTPUT_DESC / D3D12_SO_DECLARATION_ENTRY) and the
    // packing rules measured for the same declaration
    // (tools/oracle_probe/d3d11_stream_out_probe.c). A gap is a NULL
    // SemanticName; its ComponentCount may exceed 4.
    const auto refuse = [&](const char* why) {
        d3d12_diag("%s: stream output: %s", api, why);
        return static_cast<u32>(E_INVALIDARG);
    };
    const u32 entries = src.stream_output_entries;
    if (entries == 0) return S_OK;
    if (src.so_declaration == 0) return refuse("pSODeclaration is NULL");
    if (entries > D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT) {
        return refuse("too many declaration entries");
    }
    if (src.so_num_strides > D3D12_SO_BUFFER_SLOT_COUNT ||
        (src.so_num_strides != 0 && src.so_strides == 0)) {
        return refuse("bad stride array");
    }
    if (src.so_rasterized_stream != D3D12_SO_NO_RASTERIZED_STREAM &&
        src.so_rasterized_stream >= D3D12_SO_STREAM_COUNT) {
        return refuse("RasterizedStream out of range");
    }
    // Learn: the root signature must allow stream output. The documented
    // failure is CreateGraphicsPipelineState when a geometry shader streams
    // without D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT; the same page
    // requires the flag whenever stream output is used.
    if (pso.root == nullptr ||
        (pso.root->flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT) ==
            0) {
        return refuse("root signature lacks ALLOW_STREAM_OUTPUT");
    }

    const bool geometry = src.gs != 0 && shader_present(src.gs);
    const bool domain = src.ds != 0 && shader_present(src.ds);
    std::vector<u8> producer_bytes;
    ::vitreo::graphics::ShaderStage producer = ::vitreo::graphics::ShaderStage::Vertex;
    if (geometry) {
        producer = ::vitreo::graphics::ShaderStage::Geometry;
        if (u32 error = read_shader_bytes(src.gs, producer_bytes); error != S_OK) {
            return error;
        }
    } else if (domain) {
        producer = ::vitreo::graphics::ShaderStage::Domain;
        if (u32 error = read_shader_bytes(src.ds, producer_bytes); error != S_OK) {
            return error;
        }
    } else {
        producer_bytes = pso.vs->bytecode;
    }
    if (producer_bytes.empty()) return refuse("no producing shader");
    const auto container =
        ::vitreo::graphics::parse_dxbc(producer_bytes.data(), producer_bytes.size());
    if (!container.valid() || container.stage != producer) {
        return refuse("stream output shader is not that stage");
    }
    u32 declared_streams = 1u;
    if (geometry) {
        declared_streams = 0;
        for (const auto& out : container.output_signature) {
            if (out.stream < D3D12_SO_STREAM_COUNT) {
                declared_streams |= 1u << out.stream;
            }
        }
        if (declared_streams == 0) declared_streams = 1u;
    }

    const auto& layout = layout::D3D12_SO_DECLARATION_ENTRY[m_is_64bit];
    std::vector<StreamOutputEntry> parsed;
    parsed.reserve(entries);
    std::array<u32, D3D12_SO_BUFFER_SLOT_COUNT> slot_dwords{};
    std::array<bool, D3D12_SO_BUFFER_SLOT_COUNT> slot_used{};
    std::array<u32, D3D12_SO_BUFFER_SLOT_COUNT> slot_stream{};
    std::array<u32, D3D12_SO_STREAM_COUNT> stream_slots{};
    std::array<std::array<u8, 64>, D3D12_SO_STREAM_COUNT> written{};
    u32 highest_slot = 0;
    for (u32 index = 0; index < entries; ++index) {
        const GuestAddr base =
            src.so_declaration + static_cast<GuestAddr>(index) * layout.size;
        const u32 stream = read_u32(base + layout.Stream);
        GuestAddr name_address = 0;
        if (!read_pointer(base + layout.SemanticName, name_address)) {
            return refuse("declaration unreadable");
        }
        const u32 semantic_index = read_u32(base + layout.SemanticIndex);
        const auto start = m_memory.read_u8(base + layout.StartComponent);
        const auto count = m_memory.read_u8(base + layout.ComponentCount);
        const auto slot = m_memory.read_u8(base + layout.OutputSlot);
        if (start.is_err() || count.is_err() || slot.is_err()) {
            return refuse("declaration unreadable");
        }
        if (stream >= D3D12_SO_STREAM_COUNT ||
            (declared_streams & (1u << stream)) == 0) {
            return refuse("entry names a stream the shader does not produce");
        }
        StreamOutputEntry entry{};
        entry.stream = stream;
        entry.slot = slot.value();
        entry.start_component = start.value();
        entry.component_count = count.value();
        if (entry.slot >= D3D12_SO_BUFFER_SLOT_COUNT) {
            return refuse("OutputSlot out of range");
        }
        if (slot_used[entry.slot] && slot_stream[entry.slot] != entry.stream) {
            return refuse("one slot takes two streams");
        }
        if (entry.component_count == 0) return refuse("ComponentCount is 0");
        if (name_address == 0) {
            // Learn: a NULL SemanticName is a gap, and ComponentCount may
            // be greater than 4. The skipped dwords keep their old bytes.
            entry.gap = true;
        } else {
            if (entry.start_component > 3 ||
                entry.start_component + entry.component_count > 4) {
                return refuse("component range out of range");
            }
            std::string name;
            for (usize n = 0; n < 256; ++n) {
                const auto ch = m_memory.read_u8(name_address + n);
                if (ch.is_err()) return refuse("semantic unreadable");
                if (ch.value() == 0) break;
                name.push_back(static_cast<char>(ch.value()));
            }
            const ::vitreo::graphics::DxbcSignatureElement* element = nullptr;
            for (const auto& out : container.output_signature) {
                if (out.stream == entry.stream &&
                    out.semantic_index == semantic_index &&
                    semantic_equal(out.semantic_name, name)) {
                    element = &out;
                    break;
                }
            }
            if (element == nullptr) {
                return refuse("semantic is not in the stream's output signature");
            }
            const u32 wanted = ((1u << entry.component_count) - 1u)
                               << entry.start_component;
            if ((element->component_mask & wanted) != wanted) {
                return refuse("components past the element's mask");
            }
            if (element->register_num >= written[0].size()) {
                return refuse("output register out of range");
            }
            u8& used = written[entry.stream][element->register_num];
            if ((used & wanted) != 0) return refuse("component streamed twice");
            used = static_cast<u8>(used | wanted);
            entry.output_register = element->register_num;
        }
        entry.dst_dword = slot_dwords[entry.slot];
        slot_dwords[entry.slot] += entry.component_count;
        slot_used[entry.slot] = true;
        slot_stream[entry.slot] = entry.stream;
        stream_slots[entry.stream] |= 1u << entry.slot;
        highest_slot = std::max(highest_slot, entry.slot);
        parsed.push_back(entry);
    }

    std::array<u32, D3D12_SO_BUFFER_SLOT_COUNT> strides{};
    if (src.so_num_strides == 0) {
        for (u32 slot = 0; slot < D3D12_SO_BUFFER_SLOT_COUNT; ++slot) {
            strides[slot] = slot_dwords[slot] * 4u;
        }
    } else {
        if (slot_used[highest_slot] && highest_slot >= src.so_num_strides) {
            return refuse("a used slot has no stride");
        }
        for (u32 slot = 0; slot < src.so_num_strides; ++slot) {
            strides[slot] = read_u32(src.so_strides + slot * 4u);
            if (strides[slot] % 4u != 0 ||
                strides[slot] > D3D12_SO_BUFFER_MAX_STRIDE_IN_BYTES ||
                (slot_used[slot] && strides[slot] < slot_dwords[slot] * 4u)) {
                return refuse("stride is not a multiple of 4, exceeds "
                              "D3D12_SO_BUFFER_MAX_STRIDE_IN_BYTES, or is "
                              "smaller than the declared vertex");
            }
        }
    }

    // Vertex-shader and domain-shader registers are filled when that stage
    // is lowered (lower_shader_stages). A domain shader's record is its
    // outputs, one per tessellated vertex, which is what the repack reads.
    // A geometry shader's record is its outputs in ascending register order,
    // which is what the expansion buffer stores.
    std::vector<u32> registers;
    if (geometry) {
        for (const auto& out : container.output_signature) {
            if (std::find(registers.begin(), registers.end(),
                          out.register_num) == registers.end()) {
                registers.push_back(out.register_num);
            }
        }
        std::sort(registers.begin(), registers.end());
    }

    StreamOutput& so = pso.stream_output;
    so.active = true;
    so.entries = std::move(parsed);
    so.strides = strides;
    so.stream_slots = stream_slots;
    so.rasterized_stream = src.so_rasterized_stream;
    so.registers = std::move(registers);
    return S_OK;
}

/// D3D12_VIEW_INSTANCING_DESC (DirectX-Specs "View Instancing", Learn
/// D3D12_VIEW_INSTANCING_DESC): ViewInstanceCount 0 (or no subobject)
/// disables view instancing; at most D3D12_MAX_VIEW_INSTANCE_COUNT views,
/// each with a location; Flags are D3D12_VIEW_INSTANCING_FLAGS.
u32 Frontend::read_view_instancing(const PipelineSource& src,
                                   PipelineState& pso, const char* api) {
    pso.view_instance_count = 0;
    if (src.view_instances == 0) return S_OK;
    if (src.view_instances > D3D12_MAX_VIEW_INSTANCE_COUNT) {
        d3d12_diag("%s: ViewInstanceCount %u > %u", api, src.view_instances,
                   D3D12_MAX_VIEW_INSTANCE_COUNT);
        return E_INVALIDARG;
    }
    if ((src.view_flags &
         ~D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING) != 0) {
        d3d12_diag("%s: view instancing Flags 0x%x", api, src.view_flags);
        return E_INVALIDARG;
    }
    if (src.view_locations == 0) {
        d3d12_diag("%s: ViewInstanceCount %u without locations", api,
                   src.view_instances);
        return E_INVALIDARG;
    }
    const auto& l = layout::D3D12_VIEW_INSTANCE_LOCATION[m_is_64bit];
    for (u32 v = 0; v < src.view_instances; ++v) {
        const GuestAddr at = src.view_locations + v * l.size;
        const u32 viewport = read_u32(at + l.ViewportArrayIndex);
        const u32 slice = read_u32(at + l.RenderTargetArrayIndex);
        pso.view_locations[v] = {viewport, slice};
    }
    pso.view_instance_count = src.view_instances;
    pso.view_instancing_flags = src.view_flags;
    return S_OK;
}

namespace {

/// True when the (lowered, SM 5.1 + Vitreo extension) shader @p bytes reads
/// SV_ViewID: its instruction stream holds dxbc_vitreo_ext::kOpViewId.
[[nodiscard]] bool reads_view_id(const std::vector<u8>& bytes) {
    if (bytes.empty()) return false;
    const auto container = ::vitreo::graphics::parse_dxbc(bytes.data(), bytes.size());
    const std::vector<u8>& code = container.bytecode;
    const usize words = code.size() / 4;
    const auto word = [&](usize i) {
        u32 w = 0;
        std::memcpy(&w, code.data() + i * 4, 4);
        return w;
    };
    if (words < 2) return false;
    const usize end = std::min<usize>(words, word(1));
    for (usize at = 2; at < end;) {
        const u32 token = word(at);
        const u32 opcode = token & 0x7FFu;
        if (opcode == ::vitreo::graphics::dxbc_vitreo_ext::kOpViewId) return true;
        // D3D10_SB_OPCODE_CUSTOMDATA (35): the length is the next token.
        u32 length = opcode == 35u ? (at + 1 < end ? word(at + 1) : 0u)
                                   : ((token >> 24) & 0x7Fu);
        if (length == 0) return false;  // malformed: stop scanning
        at += length;
    }
    return false;
}

}  // namespace

/// ViewInstancingTier 3 (DirectX-Specs "View Instancing", tier table: "The
/// implementation of view instancing always occurs at the first shader
/// stage that references SV_ViewID or the rasterizer, whichever is
/// earlier"): which stage of @p src that is. The input assembler never
/// depends on the view ("view instancing doesn't interact with the Input
/// Assembler"). An amplification shader has no SV_ViewID (DirectX-Specs
/// "Mesh Shader": "Amplification shaders do not support SV_ViewID input"),
/// so one that somehow reads it loops the whole dispatch.
u32 Frontend::view_instancing_split(const PipelineSource& src, bool mesh) {
    const auto reads = [&](GuestAddr bytecode) {
        if (bytecode == 0 || !shader_present(bytecode)) return false;
        std::vector<u8> bytes;
        if (read_shader_bytes(bytecode, bytes) != S_OK) return true;  // unknown: loop
        return reads_view_id(bytes);
    };
    if (mesh) {
        if (reads(src.as)) return kViLoop;
        if (reads(src.ms)) return kViMesh;
        return kViMeshRaster;
    }
    if (reads(src.vs)) return kViLoop;
    if (reads(src.hs)) return kViHull;
    if (reads(src.ds)) return kViDomain;
    if (reads(src.gs)) return kViGeometry;
    return kViRaster;
}

/// View instancing by draw-level looping (ViewInstancingTier 2): view 0 is
/// @p pso itself; views 1.. are pipelines of the same description whose
/// shaders were translated with their SV_ViewID. Replay draws each enabled
/// view with its location applied (Replayer::draw).
u32 Frontend::build_view_pipelines(const PipelineSource& src,
                                   PipelineState& pso, const char* api) {
    for (u32 v = 1; v < pso.view_instance_count; ++v) {
        auto view = std::make_unique<PipelineState>();
        view->compute = pso.compute;
        view->graphics = pso.graphics;
        view->flags = pso.flags;
        view->node_mask = pso.node_mask;
        view->view_id = v;
        PipelineSource one = src;
        one.view_instances = 0;
        one.view_instancing_present = false;
        one.cached_blob = 0;
        one.cached_size = 0;
        const u32 saved = build_scratch().view_id;
        build_scratch().view_id = v;
        const u32 error = build_pipeline(one, *view, api);
        build_scratch().view_id = saved;
        if (error != S_OK) return error;
        pso.views[v] = std::move(view);
    }
    return S_OK;
}

Frontend::BuildScratch& Frontend::build_scratch() {
    thread_local BuildScratch scratch;
    return scratch;
}

void Frontend::resolve_pipeline_root(PipelineSource& src) {
    src.root_resolved = true;
    src.root_live = false;
    src.root_layout.reset();
    src.root_blob_hash = 0;
    if (src.root == 0) return;
    if (const RootSignature* root =
            find<RootSignature>(src.root, Kind::RootSignature)) {
        src.root_live = true;
        src.root_layout = root->layout;
        src.root_blob_hash = root->blob_hash;
    }
}

void CompiledShader::set_declarations(
    const std::vector<::vitreo::graphics::DxbcBindingDeclaration>& list) {
    using Class = ::vitreo::graphics::DxbcRegisterClass;
    declarations = list;
    declared = {};
    for (const auto& declaration : declarations) {
        std::span<u64> bits;
        switch (declaration.register_class) {
        case Class::ConstantBuffer: bits = declared.cbv; break;
        case Class::ShaderResource: bits = declared.srv; break;
        case Class::UnorderedAccess:
            bits = declared.uav;
            declared.any_uav = true;
            break;
        default: break;
        }
        if (declaration.space != 0) continue;
        for (u64 reg = declaration.lower; reg <= declaration.upper && reg < bits.size() * 64u; ++reg) {
            bits[reg / 64u] |= u64{1} << reg % 64u;
        }
    }
}

const CompiledShader ShaderRef::NONE{};

void InputLayout::set(std::vector<InputElement> elements) {
    m_list = elements.empty() ? nullptr
                              : std::make_shared<const std::vector<InputElement>>(std::move(elements));
}

void InputLayout::share(std::vector<InputElement> elements) {
    static std::mutex mutex;
    static std::unordered_multimap<u64, std::weak_ptr<const std::vector<InputElement>>> lists;
    u64 key = elements.size();
    for (const InputElement& e : elements) {
        const u32 numbers[] = {e.semantic_index, e.format,     e.input_slot,
                               e.aligned_offset, e.slot_class, e.step_rate};
        key = fnv1a(numbers, sizeof(numbers), fnv1a(e.semantic.data(), e.semantic.size(), key));
    }
    if (elements.empty()) {
        m_list = nullptr;
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    auto [at, end] = lists.equal_range(key);
    while (at != end) {
        auto list = at->second.lock();
        if (list && *list == elements) {
            m_list = std::move(list);
            return;
        }
        // The last pipeline with that list is gone.
        at = list ? std::next(at) : lists.erase(at);
    }
    set(std::move(elements));
    lists.emplace(key, m_list);
}

PipelineState::~PipelineState() {
    ::vitreo::graphics::frame_profile::adjust_live("psos", -1);
    ::vitreo::graphics::frame_profile::adjust_live("pso-text-KB",
                                                  -static_cast<i64>(counted_text_kb));
    if (keep_draw_pipelines && !used.load(std::memory_order_relaxed)) {
        kept_unused.fetch_sub(1, std::memory_order_relaxed);
    }
    if (!deferred) return;
    std::unique_lock lock(deferred->mutex);
    deferred->wait_not_running(lock);
    deferred->state = DeferredPipelineBuild::State::Done;
    deferred->finished.store(true, std::memory_order_release);
}

void DeferredPipelineBuild::wait_done(std::unique_lock<std::mutex>& lock) {
    if (state == State::Running) work.lend(QOS_CLASS_USER_INTERACTIVE);
    done.wait(lock, [&] { return state == State::Done; });
}

void DeferredPipelineBuild::wait_not_running(std::unique_lock<std::mutex>& lock) {
    if (state == State::Running) work.lend(QOS_CLASS_USER_INTERACTIVE);
    done.wait(lock, [&] { return state != State::Running; });
}

namespace {

/// A frame that waited for Metal's compiler is a visible hitch: say where it
/// waited, the first times.
/// @p longest: what the slowest of them took by itself, where it is known.
void note_build_stall(const char* where, usize builds,
                      std::chrono::steady_clock::time_point start,
                      std::chrono::steady_clock::time_point created,
                      std::chrono::steady_clock::duration longest = {}) {
    using std::chrono::duration_cast, std::chrono::milliseconds;
    const auto waited =
        duration_cast<milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (waited < 50) return;
    static std::atomic<unsigned> lines{0};
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 200) return;
    std::fprintf(stderr,
                 "[d3d12] %s waited %lld ms for %zu pipeline compiles (created %lld ms "
                 "before, the longest took %lld ms)\n",
                 where, static_cast<long long>(waited), builds,
                 static_cast<long long>(
                     duration_cast<milliseconds>(start - created).count()),
                 static_cast<long long>(duration_cast<milliseconds>(longest).count()));
}

/// A draw compiles a pipeline itself, one that no build made ahead of it.
class DrawCompile {
public:
    DrawCompile(Frontend& frontend, const PipelineState& pso)
        : m_waits(frontend.m_build_pool),
          m_created(pso.deferred ? pso.deferred->created : m_start) {}
    ~DrawCompile() {
        note_build_stall("a first draw", 1, m_start, m_created,
                         std::chrono::steady_clock::now() - m_start);
    }
    DrawCompile(const DrawCompile&) = delete;
    DrawCompile& operator=(const DrawCompile&) = delete;

private:
    Frontend::BuildPool::FrameWaits m_waits;
    const std::chrono::steady_clock::time_point m_start{std::chrono::steady_clock::now()};
    const std::chrono::steady_clock::time_point m_created;
};

}  // namespace

namespace {

/// An identifier of the shader that takes most of the pipeline's compile
/// time, 0 for none. Pipelines with the same shader share one copy of its
/// bytecode, so the address of that copy serves. An address reused after the
/// copy was freed is harmless: the identifier only decides the order of
/// compiles.
[[nodiscard]] u64 main_shader(const PipelineState& pso) {
    const CompiledShader& shader = pso.compute ? *pso.cs : pso.ps->present ? *pso.ps : *pso.vs;
    return reinterpret_cast<u64>(shader.bytecode.copy());
}

}  // namespace

bool Frontend::defer_backend_build(PipelineState& pso, bool waited_for) {
    pso.deferred = std::make_shared<DeferredPipelineBuild>();
    const bool listed = m_drawn_pipelines->listed(pso.cache_digest);
    pso.main_shader = main_shader(pso);
    pso.keep_draw_pipelines = !pso.compute && m_build_pool.keep_unused_pipeline();
    m_build_pool.submit(pso.deferred, &pso, listed, pso.main_shader, waited_for);
    return listed;
}

void Frontend::run_backend_build(PipelineState& pso, bool urgent) {
    if (pso.compute) {
        if (build_scratch().libraries_only) {
            precompile_function(*pso.cs);
            return;
        }
        // A refusal was E_INVALIDARG from the creation when it ran inline;
        // Metal refusing MSL the translator produced is a translator gap,
        // logged UNIMPLEMENTED, and the pipeline's dispatches are skipped.
        (void)compile_compute_backend(pso, "CreatePipelineState (backend compile)");
        pso.draw_pipelines_kept = true;
        return;
    }
    const bool keep = pso.keep_draw_pipelines || pso.used.load(std::memory_order_acquire);
    precompile_draw_functions(pso, keep, urgent);
    pso.draw_pipelines_kept = keep && !build_scratch().libraries_only;
}

void Frontend::finish_claimed_build(PipelineState& pso, DeferredPipelineBuild& build,
                                    bool urgent) {
    for (;;) {
        run_backend_build(pso, urgent);
        std::lock_guard lock(build.mutex);
        // A list bound the pipeline meanwhile: once more, to keep them.
        if (!pso.draw_pipelines_kept && pso.used.load(std::memory_order_relaxed)) {
            urgent = true;
            continue;
        }
        build.work.end();
        build.took = std::chrono::steady_clock::now() - build.started;
        build.state = DeferredPipelineBuild::State::Done;
        build.finished.store(true, std::memory_order_release);
        build.done.notify_all();
        return;
    }
}

void Frontend::store_libraries(PipelineState& pso, DeferredPipelineBuild& build) {
    build_scratch().libraries_only = true;
    run_backend_build(pso);
    build_scratch().libraries_only = false;
    {
        std::lock_guard lock(build.mutex);
        if (!pso.used.load(std::memory_order_relaxed)) {
            // From here on the pipeline may be destroyed.
            build.work.end();
            build.state = DeferredPipelineBuild::State::Queued;
            build.done.notify_all();
            return;
        }
    }
    finish_claimed_build(pso, build, true);
}

void Frontend::ensure_backend_built(PipelineState& pso) {
    DeferredPipelineBuild* build = pso.deferred.get();
    if (build == nullptr || build->finished.load(std::memory_order_acquire)) return;
    const BuildPool::FrameWaits waits(m_build_pool);
    std::unique_lock lock(build->mutex);
    build->wait_not_running(lock);
    if (build->state == DeferredPipelineBuild::State::Done) return;
    build->start();
    lock.unlock();
    finish_claimed_build(pso, *build, true);
}

void Frontend::BuildPool::submit(std::shared_ptr<DeferredPipelineBuild> build,
                                 PipelineState* pso, bool listed, u64 shader,
                                 bool waited_for) {
    std::lock_guard lock(m_mutex);
    // After stop() the build stays Queued: its first use runs it.
    if (m_stopping) return;
    if (m_threads.empty()) {
        // Two of them are there for a frame, whatever the background does.
        const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
        m_background_threads = std::clamp(cores - 2u, 2u, 14u);
        m_precache_threads = std::clamp(cores / 2u, 2u, 8u);
        const unsigned count = std::clamp(cores, m_background_threads + 2u, 16u);
        for (unsigned i = 0; i < count; ++i) m_threads.emplace_back([this] { worker(); });
    }
    const Clock::time_point now = Clock::now();
    count_creation(now);
    const Order order =
        waited_for && creation_wait_left(now) > Clock::duration::zero() ? Order::Waited
        : listed                                                        ? Order::Listed
        : presenting(now) && m_new.size() < MAX_NEW                     ? Order::New
                                                                        : Order::Rest;
    enqueue({std::move(build), pso}, order, shader);
    m_wake.notify_one();
}

void Frontend::BuildPool::enqueue(Item item, Order order, u64 shader) {
    if (order == Order::Waited) {
        m_urgent.push_back(std::move(item));
    } else if (order == Order::Listed) {
        m_listed.push_back(std::move(item));
    } else if (order == Order::New) {
        m_new.push_back(std::move(item));
    } else if (shader != 0 && m_used_shaders.contains(shader)) {
        m_related.push_back(std::move(item));
    } else {
        if (shader != 0) m_queued_by_shader.emplace(shader, item);
        m_queue.push_back(std::move(item));
    }
}

bool Frontend::BuildPool::prioritize(std::shared_ptr<DeferredPipelineBuild> build,
                                     PipelineState* pso) {
    {
        std::lock_guard lock(m_mutex);
        if (m_stopping || m_threads.empty()) return false;
        m_urgent.push_back({std::move(build), pso, true});
        ++m_frame_waits;
    }
    m_wake.notify_one();
    return true;
}

void Frontend::BuildPool::shader_used(u64 shader) {
    if (shader == 0) return;
    std::lock_guard lock(m_mutex);
    if (!m_used_shaders.insert(shader).second) return;
    const auto [first, last] = m_queued_by_shader.equal_range(shader);
    // Still in m_queue as well: a worker skips one that is not Queued.
    for (auto it = first; it != last; ++it) m_related.push_back(std::move(it->second));
    m_queued_by_shader.erase(first, last);
}

void Frontend::BuildPool::count_creation(Clock::time_point now) {
    if (now - m_rate_start >= std::chrono::seconds(1)) {
        m_rate_start = now;
        m_rate_count = 0;
    }
    if (++m_rate_count >= PRECACHE_RATE) m_last_precache = now;
}

bool Frontend::BuildPool::keep_unused_pipeline() {
    std::lock_guard lock(m_mutex);
    if (Clock::now() - m_last_precache < PLAY_AFTER ||
        PipelineState::kept_unused.load(std::memory_order_relaxed) >= MAX_KEPT_UNUSED) {
        return false;
    }
    PipelineState::kept_unused.fetch_add(1, std::memory_order_relaxed);
    return true;
}

namespace {

/// Whether a thread runs the build of @p pipeline now.
[[nodiscard]] bool compiling(const Object& pipeline) {
    const auto& build = static_cast<const PipelineState&>(pipeline).deferred;
    return build && build->state == DeferredPipelineBuild::State::Running;
}

}  // namespace

void Frontend::BuildPool::retire(std::unique_ptr<Object> pipeline) {
    if (!compiling(*pipeline)) return;  // destroyed here
    std::lock_guard lock(m_mutex);
    if (!m_stopping && compiling(*pipeline)) m_retired.push_back(std::move(pipeline));
}

void Frontend::BuildPool::destroy_retired() {
    std::vector<std::unique_ptr<Object>> gone;
    std::lock_guard lock(m_mutex);
    for (usize at = 0; at < m_retired.size();) {
        if (compiling(*m_retired[at])) {
            ++at;
            continue;
        }
        gone.push_back(std::move(m_retired[at]));
        m_retired[at] = std::move(m_retired.back());
        m_retired.pop_back();
    }
}

void Frontend::BuildPool::Parts::run(usize claimed) {
    usize ran = 0;
    if (claimed != NONE) {
        parts[claimed]();
        ++ran;
    }
    for (usize at; (at = next.fetch_add(1, std::memory_order_relaxed)) < parts.size(); ++ran) {
        parts[at]();
    }
    if (ran == 0) return;
    std::lock_guard lock(mutex);
    left -= ran;
    if (left == 0) done.notify_all();
}

void Frontend::BuildPool::run_parts(std::span<const std::function<void()>> parts) {
    const auto shared = std::make_shared<Parts>();
    shared->parts = parts;
    shared->left = parts.size();
    if (parts.size() > 1) {
        {
            std::lock_guard lock(m_mutex);
            if (!m_stopping && !m_threads.empty()) m_parts.push_back(shared);
        }
        for (usize i = 1; i < parts.size(); ++i) m_wake.notify_one();
    }
    shared->run();
    if (parts.size() > 1) {
        std::lock_guard lock(m_mutex);
        std::erase(m_parts, shared);
    }
    std::unique_lock lock(shared->mutex);
    shared->done.wait(lock, [&] { return shared->left == 0; });
}

void Frontend::BuildPool::note_present() noexcept {
    const auto ns = [](Clock::duration d) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    };
    t_presented = Clock::now();
    const i64 now = ns(t_presented.time_since_epoch());
    const i64 before = m_last_present_ns.exchange(now, std::memory_order_relaxed);
    m_last_gap_ns.store(now - before, std::memory_order_relaxed);
    const bool steady = before - m_steady_since_ns.load(std::memory_order_relaxed) >=
                        ns(PLAY_AFTER);
    if (now - before > ns(steady ? PLAY_ENDS : PLAY_FRAME_GAP)) {
        m_steady_since_ns.store(now, std::memory_order_relaxed);
    }
}

bool Frontend::BuildPool::presenting(Clock::time_point now) const {
    const Clock::time_point last = at(m_last_present_ns);
    return now - last < PLAY_ENDS && last - at(m_steady_since_ns) >= PLAY_AFTER;
}

bool Frontend::BuildPool::in_play(Clock::time_point now) const {
    return presenting(now) && !in_precache(now);
}

bool Frontend::BuildPool::frame_overdue(Clock::time_point now) const {
    const Clock::duration usual = std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds(m_last_gap_ns.load(std::memory_order_relaxed)));
    return presenting(now) &&
           now - at(m_last_present_ns) > std::clamp(usual * 2, OVERDUE_MIN, OVERDUE_MAX);
}

void Frontend::BuildPool::frame_waits(int change) {
    std::lock_guard lock(m_mutex);
    m_frame_waits += static_cast<unsigned>(change);
    if (m_frame_waits == 0 && has_work(Clock::now())) m_wake.notify_all();
}

Frontend::BuildPool::Clock::duration Frontend::BuildPool::creation_wait_left(
    Clock::time_point now) {
    // Creations this far apart are not one precache.
    if (now - m_last_creation >= BURST_GAP) {
        m_creation_waited = {};
        m_listed_wait_end = {};
    }
    m_last_creation = std::max(m_last_creation, now);
    return CREATION_WAIT_BUDGET - m_creation_waited;
}

bool Frontend::BuildPool::creation_waits() {
    const Clock::time_point now = Clock::now();
    if (t_presented != Clock::time_point{} && now - t_presented < PRESENTS_FROM) return false;
    std::lock_guard lock(m_mutex);
    return now >= m_no_creation_wait_until;
}

void Frontend::BuildPool::finish_at_creation(DeferredPipelineBuild& build) {
    const Clock::time_point start = Clock::now();
    Clock::duration left{};
    {
        std::lock_guard lock(m_mutex);
        if (m_stopping || m_threads.empty()) return;
        left = creation_wait_left(start);
    }
    if (left <= Clock::duration::zero()) return;
    bool overdue = false;
    {
        std::unique_lock lock(build.mutex);
        while (build.state != DeferredPipelineBuild::State::Done) {
            const Clock::time_point now = Clock::now();
            overdue = frame_overdue(now);
            if (overdue || now - start >= left) break;
            (void)build.done.wait_for(
                lock, std::min<Clock::duration>(left - (now - start),
                                                std::chrono::milliseconds(10)));
        }
    }
    const Clock::time_point end = Clock::now();
    std::lock_guard lock(m_mutex);
    if (overdue) m_no_creation_wait_until = end + NO_CREATION_WAIT;
    m_last_creation = std::max(m_last_creation, end);
    m_creation_waited += end - start;
}

void Frontend::BuildPool::hold_back_creation() {
    std::unique_lock lock(m_mutex);
    if (m_listed.size() <= LISTED_AHEAD || in_play(Clock::now())) return;
    if (m_listed_wait_end == Clock::time_point{}) {
        m_listed_wait_end = Clock::now() + LISTED_WAIT_BUDGET;
    }
    if (has_work(Clock::now())) m_wake.notify_all();
    (void)m_listed_taken.wait_until(lock, m_listed_wait_end, [&] {
        return m_stopping || m_listed.size() <= LISTED_AHEAD;
    });
    m_last_creation = std::max(m_last_creation, Clock::now());
}

bool pipeline_writes_from_graphics(const PipelineState& pso) {
    if (pso.compute) return false;
    if (pso.stream_output.active) return true;
    // DXIL is lowered to SM 5.1 first, so every shader has its declarations.
    for (const CompiledShader* shader :
         {&*pso.vs, &*pso.ps, &*pso.tessellation.hull, &*pso.tessellation.domain_stage,
          &*pso.geometry.kernel, &*pso.mesh.as, &*pso.mesh.ms}) {
        for (const auto& declaration : shader->declarations) {
            if (declaration.register_class ==
                ::vitreo::graphics::DxbcRegisterClass::UnorderedAccess) {
                return true;
            }
        }
    }
    return false;
}

bool pipeline_reads_vertex_textures(const PipelineState& pso) {
    if (pso.compute) return false;
    for (const CompiledShader* shader :
         {&*pso.vs, &*pso.tessellation.hull, &*pso.tessellation.domain_stage,
          &*pso.geometry.kernel, &*pso.mesh.as, &*pso.mesh.ms}) {
        for (const auto& declaration : shader->declarations) {
            // dcl_resource (88) of another dimension than buffer (1).
            if (declaration.opcode == 88u && declaration.dimension != 1u) return true;
        }
    }
    return false;
}

void Frontend::note_pipeline_use(Recording& rec, PipelineState& pso) {
    u8 use = pso.graphics_use.load(std::memory_order_relaxed);
    if (use == 0) [[unlikely]] {
        use = static_cast<u8>(PipelineState::kUseKnown |
                              (pipeline_writes_from_graphics(pso) ? PipelineState::kUseWrites : 0u) |
                              (pipeline_reads_vertex_textures(pso) ? PipelineState::kUseVertexTextures
                                                                   : 0u));
        pso.graphics_use.store(use, std::memory_order_relaxed);
    }
    rec.graphics_writes = rec.graphics_writes || (use & PipelineState::kUseWrites) != 0;
    rec.vertex_textures = rec.vertex_textures || (use & PipelineState::kUseVertexTextures) != 0;
    if (!pso.deferred) return;
    if (!pso.used.load(std::memory_order_acquire)) {
        std::unique_lock lock(pso.deferred->mutex);
        if (!pso.used.load(std::memory_order_relaxed)) {
            // No list before this one can draw with it: a finished build that
            // released its pipelines runs once more, and keeps them.
            if (pso.deferred->state == DeferredPipelineBuild::State::Done &&
                !pso.draw_pipelines_kept && m_build_pool.running()) {
                pso.deferred->state = DeferredPipelineBuild::State::Queued;
                pso.deferred->finished.store(false, std::memory_order_release);
            }
            pso.used.store(true, std::memory_order_release);
            lock.unlock();
            if (pso.keep_draw_pipelines) {
                PipelineState::kept_unused.fetch_sub(1, std::memory_order_relaxed);
            }
            m_drawn_pipelines->note(pso.cache_digest);
            m_build_pool.shader_used(pso.main_shader);
        }
    }
    if (pso.deferred->finished.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lock(pso.deferred->mutex);
        if (pso.deferred->state == DeferredPipelineBuild::State::Running) {
            pso.deferred->work.lend(QOS_CLASS_USER_INTERACTIVE);
        }
    }
    if (m_build_pool.prioritize(pso.deferred, &pso)) rec.pending_builds.push_back(pso.deferred);
}

void Frontend::wait_for_list_builds(
    const std::vector<std::shared_ptr<const Recording>>& lists) {
    std::vector<std::shared_ptr<DeferredPipelineBuild>> waiting;
    for (const auto& list : lists) {
        for (const auto& build : list->pending_builds) {
            if (!build->finished.load(std::memory_order_acquire)) waiting.push_back(build);
        }
    }
    if (waiting.empty() || !m_build_pool.running()) return;
    // Windows compiled these at creation; here the pool finishes them while
    // every other thread keeps the frontend. Held more deeply, the lock
    // stays and the replay builds what is left itself.
    FrontendUnlock unlocked(*this);
    if (!unlocked.released()) return;
    const BuildPool::FrameWaits waits(m_build_pool);
    const auto start = std::chrono::steady_clock::now();
    auto oldest = start;
    std::chrono::steady_clock::duration longest{};
    for (const auto& build : waiting) {
        oldest = std::min(oldest, build->created);
        std::unique_lock lock(build->mutex);
        build->wait_done(lock);
        longest = std::max(longest, build->took);
    }
    note_build_stall("ExecuteCommandLists", waiting.size(), start, oldest, longest);
}

void Frontend::BuildPool::stop() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_all();
    m_listed_taken.notify_all();
    for (std::thread& thread : m_threads) {
        if (thread.joinable()) thread.join();
    }
    m_threads.clear();
    m_retired.clear();
}

bool Frontend::BuildPool::background_may_start(Clock::time_point now) const {
    if (m_background_running >= m_background_threads) return false;
    // One that starts now takes a core from the compile a frame waits for,
    // and from the next ones: a frame often needs several in turn.
    if (m_frame_waits != 0 && presenting(now)) return false;
    return (m_urgent_running == 0 && m_urgent.empty()) || !in_play(now);
}

unsigned Frontend::BuildPool::backlog_threads(Clock::time_point now) const {
    if (in_precache(now)) return m_precache_threads;
    return presenting(now) ? m_play_threads : m_background_threads;
}

bool Frontend::BuildPool::has_work(Clock::time_point now) {
    if (!m_urgent.empty()) return true;
    for (const auto& parts : m_parts) {
        if (parts->next.load(std::memory_order_relaxed) < parts->parts.size()) return true;
    }
    return background_queue(now) != nullptr;
}

std::deque<Frontend::BuildPool::Item>* Frontend::BuildPool::background_queue(
    Clock::time_point now) {
    if (!background_may_start(now)) return nullptr;
    if (!m_listed.empty()) return &m_listed;
    if (!m_new.empty()) return &m_new;
    if (m_backlog_running >= backlog_threads(now)) return nullptr;
    if (!m_related.empty()) return &m_related;
    return m_queue.empty() ? nullptr : &m_queue;
}

bool Frontend::BuildPool::take(Work& work, Clock::time_point now) {
    work = {};
    for (const auto& parts : m_parts) {
        const usize part = parts->next.fetch_add(1, std::memory_order_relaxed);
        if (part >= parts->parts.size()) continue;
        work.parts = parts;
        work.part = part;
        ++m_urgent_running;
        return true;
    }
    if (!m_urgent.empty()) {
        work.item = std::move(m_urgent.front());
        m_urgent.pop_front();
        ++m_urgent_running;
        return true;
    }
    std::deque<Item>* const from = background_queue(now);
    if (from == nullptr) return false;
    work.background = true;
    work.backlog = from == &m_related || from == &m_queue;
    work.item = std::move(from->front());
    from->pop_front();
    ++m_background_running;
    if (work.backlog) ++m_backlog_running;
    if (from == &m_listed && m_listed.size() <= LISTED_AHEAD) m_listed_taken.notify_all();
    if (m_queue.empty()) m_queued_by_shader.clear();
    return true;
}

unsigned Frontend::BuildPool::play_threads(unsigned before, double idle, unsigned running,
                                           unsigned most) {
    if (idle < 0) return before;
    // Up one at a time, down at once: the program's own load moves faster
    // than a measurement.
    const double room = std::max(0.0, idle + running - IDLE_CORES_LEFT);
    return std::clamp(std::min(static_cast<unsigned>(room), before + 1u), MIN_PLAY_THREADS,
                      std::max(most, MIN_PLAY_THREADS));
}

void Frontend::BuildPool::measure_spare(Clock::time_point now) {
    if (now - m_spare_measured < SPARE_WINDOW) return;
    // What was idle long before says nothing about now.
    const bool recent = now - m_spare_measured < SPARE_WINDOW * 8;
    m_spare_measured = now;
    const double idle = m_idle_cores.take();
    m_play_threads =
        play_threads(m_play_threads, recent ? idle : -1, m_backlog_running, m_background_threads);
}

void Frontend::BuildPool::finished(const Work& work) {
    if (work.backlog) measure_spare(Clock::now());
    if (work.background) {
        --m_background_running;
        if (work.backlog) --m_backlog_running;
    } else {
        --m_urgent_running;
        if (work.item.bound) --m_frame_waits;
    }
    // The background it held back; and all of its threads, not two, once the
    // program is not in play any more.
    if (has_work(Clock::now())) m_wake.notify_all();
}

void Frontend::BuildPool::wait_for_work(std::unique_lock<std::mutex>& lock) {
    while (!m_stopping && !has_work(Clock::now())) {
        const bool queued =
            !m_listed.empty() || !m_new.empty() || !m_related.empty() || !m_queue.empty();
        // Frames and precaches end by time alone, which notifies nobody.
        if (queued) {
            (void)m_wake.wait_for(lock, LOOK_AGAIN);
        } else {
            m_wake.wait(lock);
        }
    }
}

void Frontend::BuildPool::worker() {
    pthread_setname_np("d3d12 pipeline build");
    const qos_class_t own = ::qos_class_self();
    const qos_class_t full = own == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : own;
    qos_class_t runs_at = own;
    for (;;) {
        // What Metal autoreleases for one build ends with it.
        const ::vitreo::graphics::AutoreleaseScope pool;
        Work work;
        {
            std::unique_lock lock(m_mutex);
            wait_for_work(lock);
            if (m_stopping) return;
            if (!take(work, Clock::now())) continue;
        }
        // What a frame waits for runs as the frame's own threads do. The
        // background runs below the program's threads (host_qos_class_for),
        // but not at the utility class: with every core busy that one gets a
        // tenth of what this one does.
        const qos_class_t wanted = work.background ? full : QOS_CLASS_USER_INTERACTIVE;
        if (wanted != runs_at && ::pthread_set_qos_class_self_np(wanted, 0) == 0) runs_at = wanted;
        if (work.parts) {
            work.parts->run(work.part);
        } else {
            const Item& item = work.item;
            bool run = false;
            {
                // The pipeline is alive while its build is Queued or Running:
                // ~PipelineState cancels the one and waits for the other.
                std::lock_guard lock(item.build->mutex);
                if (item.build->state == DeferredPipelineBuild::State::Queued) {
                    item.build->start();
                    run = true;
                }
            }
            if (run) {
                if (work.backlog && !m_spare_room()) {
                    m_frontend.store_libraries(*item.pso, *item.build);
                } else {
                    m_frontend.finish_claimed_build(*item.pso, *item.build, !work.background);
                }
                destroy_retired();
            }
        }
        std::lock_guard lock(m_mutex);
        finished(work);
    }
}

namespace {

/// The keys of PipelineState::VertexCullProgram::ready beside
/// corner_variants' own (below 2^34).
constexpr u64 kReadyCullIndex = u64{1} << 34;
constexpr u64 kReadyCullDecode = u64{1} << 35;
constexpr u64 kReadyNativeInstanceCull = u64{1} << 36;
/// corner_variants: three corners that share their triangle's culling.
constexpr u64 kCullPeers = u64{3} | (u64{1} << 32);

/// What PipelineState::general_vertex of @p pso is listed under.
[[nodiscard]] u64 general_vertex_digest(const PipelineState& pso) {
    return DrawnPipelineList::variant(pso.cache_digest, u64{1} << 37);
}

}  // namespace

bool Frontend::precompile_dynamic_variant(PipelineState& pso, bool keep) {
    // Only for targets a draw can bind: a description Windows accepts may
    // name a format no render-target or depth-stencil view can have (a05 pso
    // "RTVFormats[0] BC1", "DSVFormat RGBA8"), which is never drawn and which
    // Metal's pipeline validation aborts on.
    // D3D12_FORMAT_SUPPORT1_RENDER_TARGET 0x4000, _DEPTH_STENCIL 0x10000.
    for (u32 index = 0; index < pso.graphics.num_render_targets && index < 8; ++index) {
        const u32 format = pso.graphics.rtv_formats[index];
        if (format != DXGI_FORMAT_UNKNOWN &&
            (format_support(format, caps()).support1 & 0x4000u) == 0) {
            return true;
        }
    }
    if (pso.graphics.dsv_format != DXGI_FORMAT_UNKNOWN &&
        (format_support(pso.graphics.dsv_format, caps()).support1 & 0x10000u) == 0) {
        return true;
    }
    build_scratch().libraries_stored = false;
    auto made = make_render_variant(pso, {}, false, true);
    if (!made) return build_scratch().libraries_stored;
    pso.dynamic_warm = true;
    if (keep) {
        pso.dynamic_variant = std::move(made);
        pso.ready_dynamic.store(pso.dynamic_variant.get(), std::memory_order_release);
    }
    return true;
}

void Frontend::precompile_function(const CompiledShader& shader) {
    if (shader.msl.empty()) return;
    // The text says itself which stage it is for.
    ::vitreo::graphics::BackendPipelineDesc desc{};
    desc.fragment_shader_msl = shader.msl.str();
    desc.fragment_math_mode = shader.math_mode;
    desc.fragment_entry_point = "main0";
    m_backend.precompile_pipeline_functions(desc);
}

void Frontend::precompile_cull_variants(PipelineState& pso, bool keep, bool urgent) {
    // Its list draws go through the per-corner variant
    // (Replayer::cull_in_draw_vertices) or one of those that stand in for it.
    const u32 type = pso.graphics.topology_type;
    const u32 corners =
        type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT      ? 1u
        : type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE     ? 2u
        : type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ? 3u
                                                         : 0u;
    auto& cull = pso.vertex_cull;
    if (corners == 0 || cull.corner_refused) return;
    const bool triangles = corners == 3;
    const bool invariant = cull.instance_invariant.load(std::memory_order_relaxed);
    // Which of them: those earlier runs drew this pipeline through.
    const auto drawn = [&](u64 key) {
        return m_drawn_pipelines->listed(DrawnPipelineList::variant(pso.cache_digest, key));
    };
    bool native = triangles && drawn(kReadyNativeInstanceCull);
    bool peers = triangles && drawn(kCullPeers);
    bool index = triangles && drawn(kReadyCullIndex);
    bool corner = index || drawn(corners);
    if (!native && !peers && !corner) {
        // Not known. With cull distances constant within an instance, what
        // direct indexed lists take, and the per-corner variant only if this
        // program draws such pipelines without an index buffer or indirectly:
        // a frame would wait for it too. Else what lists of one instance
        // take, and long ones of several once a list has bound the pipeline.
        native = triangles && invariant && switches::d3d12::use_native_instance_cull();
        const u32 asked = m_corner_culls_drawn.load(std::memory_order_relaxed);
        corner = !native ||
                 (keep && asked != 0 &&
                  asked >= m_native_culls_drawn.load(std::memory_order_relaxed) / 8u);
        index = triangles && (!invariant || switches::d3d12::d3d12_cull_index.c_str() != nullptr);
        peers = triangles && !native && keep;
    }
    // A one-instance list: the cull index pass, then the ordinary draw over
    // the indexes it leaves; the instanced lists' decode draw when forced on.
    index = index && switches::d3d12::use_cull_index(false);
    const bool decode = index && switches::d3d12::use_cull_index(true);
    // Long indexed lists of several instances: corners share their
    // triangle's culling across a SIMD group.
    peers = peers && caps().simd_width == 32 &&
            switches::d3d12::use_cull_peers(switches::d3d12::kAutomaticCullPeerCorners, true);

    std::unique_ptr<::vitreo::graphics::BackendPipeline> made_native, made_corner, made_index,
        made_decode, made_peers;
    std::vector<std::function<void()>> parts;
    if (native) {
        parts.emplace_back([&] {
            made_native = make_render_variant(pso, {}, false, false, 0u, false, false, true);
        });
    }
    if (corner) {
        parts.emplace_back(
            [&] { made_corner = make_render_variant(pso, {}, false, false, corners); });
    }
    if (index) {
        parts.emplace_back(
            [&] { made_index = make_render_variant(pso, {}, false, false, 3u, true); });
        parts.emplace_back([&] { (void)precompile_dynamic_variant(pso, keep); });
    }
    if (decode) {
        parts.emplace_back(
            [&] { made_decode = make_render_variant(pso, {}, false, false, 3u, false, true); });
    }
    if (peers) {
        parts.emplace_back([&] {
            made_peers =
                make_render_variant(pso, {}, false, false, 3u, false, false, false, true);
        });
    }
    if (urgent) {
        // The pixel shader is in all of them but the index pass.
        parts.emplace_back([&] { precompile_function(*pso.ps); });
        m_build_pool.run_parts(parts);
    } else {
        for (const auto& part : parts) part();
    }
    if (build_scratch().libraries_only) return;
    if (native && !made_native) {
        cull.native_instance_refused = true;
        // Those lists are then drawn per corner.
        if (!corner) {
            made_corner = make_render_variant(pso, {}, false, false, corners);
            corner = true;
        }
    }
    if (corner && !made_corner) cull.corner_refused = true;
    if (index && !made_index) cull.index_refused.store(true, std::memory_order_relaxed);
    if (decode && !made_decode) cull.decode_refused.store(true, std::memory_order_relaxed);
    if (!keep) return;
    cull.native_instance_pipeline = std::move(made_native);
    cull.index_pipeline = std::move(made_index);
    cull.decode_pipeline = std::move(made_decode);
    if (corner && made_corner) cull.corner_variants.emplace(corners, std::move(made_corner));
    if (peers) {
        if (made_peers && !invariant) {
            cull.peer_cull_active.store(true, std::memory_order_relaxed);
        }
        cull.corner_variants.emplace(kCullPeers, std::move(made_peers));
    }
}

void Frontend::precompile_draw_functions(PipelineState& pso, bool keep, bool urgent) {
    if (!pso.compute && !pso.general_program &&
        m_drawn_pipelines->listed(general_vertex_digest(pso))) {
        // An earlier run had draws its record does not fit.
        if (PipelineState* general = general_vertex_pipeline(pso)) {
            precompile_draw_functions(*general, keep, urgent);
        }
    }
    if (pso.vertex_cull.active && !pso.compute && !pso.mesh.active &&
        !pso.geometry.active && !pso.tessellation.active && !pso.raster.active &&
        !pso.stream_output.active && pso.per_vertex_msl.empty() &&
        pso.view_instance_count <= 1) {
        precompile_cull_variants(pso, keep, urgent);
        return;
    }
    // A graphics pipeline's Metal render pipeline is formed at its first
    // draw (pipeline_variant: Metal bakes the draw's vertex strides in),
    // under the frontend lock on the queue's thread. Its shader functions
    // do not depend on the strides: compile them here, on the creating
    // thread, so that draw finds them compiled. Only the pipelines
    // pipeline_variant draws with these exact sources: no lowered stage, no
    // capture. A layout whose formats need a conversion, or one the shader
    // fetches itself, has its own vertex shader
    // (PipelineState::converted_vs_msl), translated here too.
    if (pso.compute || pso.mesh.active || pso.geometry.active ||
        pso.tessellation.active || pso.raster.active ||
        pso.stream_output.active || pso.vertex_cull.active ||
        !pso.per_vertex_msl.empty() || pso.view_instance_count > 1 ||
        pso.vs->msl.empty()) {
        return;
    }
    // The whole render pipeline, strides from the draw: the queue thread
    // then forms nothing at the first draw (Metal's pipeline-state compile
    // ran there, serially under the lock, about a quarter of a cold
    // creation).
    bool made = false;
    const std::array<std::function<void()>, 2> parts{
        [&] { made = precompile_dynamic_variant(pso, keep); },
        [&] { precompile_function(*pso.ps); }};
    m_build_pool.run_parts(std::span(parts).first(urgent && pso.ps->present ? 2u : 1u));
    if (made || pso.graphics.vertex_pulling) return;
    ::vitreo::graphics::BackendPipelineDesc desc{};
    desc.vertex_shader_msl =
        (pso.converted_vs_msl.empty() ? pso.vs->msl : pso.converted_vs_msl).str();
    desc.fragment_shader_msl = pso.ps->present ? pso.ps->msl.str() : std::string();
    desc.vertex_math_mode = pso.vs->math_mode;
    desc.fragment_math_mode = pso.ps->math_mode;
    desc.preserve_invariance = pso.vs->preserve_invariance;
    desc.vertex_entry_point = "main0";
    desc.fragment_entry_point = "main0";
    desc.input_primitive_class = primitive_class(pso.graphics.topology_type);
    m_backend.precompile_pipeline_functions(desc);
}

namespace {

/// The description's enumerations and SampleDesc, one refusal reason per
/// field. Checked before any shader is translated: a description Windows
/// refuses as invalid is not an UNIMPLEMENTED translation.
/// @p no_output_counts is OPTIONS19 SupportedSampleCountsWithNoOutputs.
[[nodiscard]] u32 graphics_desc_refusal(const GraphicsState& state, bool mesh,
                                        u32 no_output_counts, const char* api) {
    // One reason per field (measured, d3d12_a72_pso_target_sample_probe on
    // WARP and an RTX 4080 SUPER, x64 and x86, SM 5.0 and 6.0).
    if (state.num_render_targets > 8) {
        return refuse(E_INVALIDARG, "%s: NumRenderTargets %u is above 8", api,
                      state.num_render_targets);
    }
    // Measured (d3d12_a40_mesh_probe "pso"): a mesh pipeline takes any
    // topology type but PATCH, UNDEFINED (the stream default) included.
    // A graphics pipeline takes POINT, LINE, TRIANGLE and (with HS/DS)
    // PATCH; UNDEFINED and 5 are E_INVALIDARG (a72 pso).
    if (state.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED && !mesh) {
        return refuse(E_INVALIDARG, "%s: PrimitiveTopologyType UNDEFINED without a mesh shader",
                      api);
    }
    if (state.topology_type > D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) {
        return refuse(E_INVALIDARG, "%s: PrimitiveTopologyType %u is out of range", api,
                      state.topology_type);
    }
    // a72 pso: FillMode 2 (WIREFRAME) and 3 (SOLID) only; CullMode 1..3.
    if (state.fill_mode < D3D12_FILL_MODE_WIREFRAME || state.fill_mode > D3D12_FILL_MODE_SOLID) {
        return refuse(E_INVALIDARG, "%s: FillMode %u is out of range", api, state.fill_mode);
    }
    if (state.cull_mode < D3D12_CULL_MODE_NONE || state.cull_mode > D3D12_CULL_MODE_BACK) {
        return refuse(E_INVALIDARG, "%s: CullMode %u is out of range", api, state.cull_mode);
    }
    // SampleDesc. With a render-target or depth-stencil format, Count 0 is
    // E_INVALIDARG and the count and quality are checked against the first
    // format below. With no output format (NumRenderTargets 0 or every
    // format below it UNKNOWN, and no DSVFormat), the count is 0 or one of
    // OPTIONS19 SupportedSampleCountsWithNoOutputs (2^n for bit n), and the
    // quality is 0, or D3D12_STANDARD_MULTISAMPLE_PATTERN above one sample
    // (measured, a72 pso: {0,0} {1,0} {2,0} {4,0} {8,0} {16,0} and
    // {2..16,0xFFFFFFFF} S_OK; {3,0} {32,0} {33,0}, quality 1,
    // {0|1,0xFFFFFFFF} and every 0xFFFFFFFE E_INVALIDARG). Count 0 then
    // draws as one sample (a72 draw: coverage 0x1, as Count 1).
    {
        const bool outputs =
            !no_color_formats(state) || state.dsv_format != DXGI_FORMAT_UNKNOWN;
        const u32 count = state.sample_count;
        if (outputs && count == 0) {
            return refuse(E_INVALIDARG,
                          "%s: SampleDesc.Count 0 with a render-target or depth-stencil "
                          "format",
                          api);
        }
        if (!outputs) {
            const bool power = count != 0 && (count & (count - 1)) == 0 && count <= 16;
            const u32 bit = power ? static_cast<u32>(__builtin_ctz(count)) : 0u;
            if (count != 0 &&
                (!power || (no_output_counts & (1u << bit)) == 0)) {
                return refuse(E_INVALIDARG,
                              "%s: SampleDesc.Count %u with no output is not one of "
                              "SupportedSampleCountsWithNoOutputs 0x%x",
                              api, count, no_output_counts);
            }
            if (state.sample_quality != 0 &&
                !(state.sample_quality == 0xFFFFFFFFu && count > 1)) {
                return refuse(E_INVALIDARG,
                              "%s: SampleDesc {%u, 0x%x} with no output: the quality is "
                              "neither 0 nor the standard pattern",
                              api, count, state.sample_quality);
            }
        }
    }
    return S_OK;
}

}  // namespace

u32 Frontend::build_pipeline_unlocked(PipelineSource& src, PipelineState& pso,
                                      const char* api) {
    // (a) Under the lock: every frontend object the build reads. The rest of
    // the description stays in guest memory, which the frontend lock never
    // guarded -- the calling thread owns it for the call (Learn: the
    // description is an in-parameter), and other guest threads write guest
    // memory without the lock either way. The capabilities are made once,
    // then only read.
    resolve_pipeline_root(src);
    (void)caps();
    const GuestAddr device = pso.device;
    const u64 device_serial = [&] {
        const Device* owner = find<Device>(device, Kind::Device);
        return owner != nullptr ? owner->serial : 0;
    }();
    u32 built = S_OK;
    {
        // (b) Without it: DXIL lowering, DXBC -> SPIR-V -> MSL and the Metal
        // compiles (each synchronized on its own: lower_dxil's memo, the
        // backend's function cache, unimplemented's log; the per-build
        // translation parameters are per thread, build_scratch). A thread
        // that holds the lock more than once keeps it: its outer frames
        // still hold references into the frontend.
        FrontendUnlock unlocked(*this);
        const u32 running =
            m_builds_in_flight.fetch_add(1, std::memory_order_relaxed) + 1;
        u32 peak = m_builds_in_flight_peak.load(std::memory_order_relaxed);
        while (running > peak &&
               !m_builds_in_flight_peak.compare_exchange_weak(
                   peak, running, std::memory_order_relaxed)) {
        }
        {
            // The Metal compile of what build_pipeline translates waits on the
            // build pool (DeferredPipelineBuild); everything that can refuse
            // the call runs here.
            struct DeferScope {
                const PipelineState*& slot;
                const PipelineState* saved;
                ~DeferScope() { slot = saved; }
            } defer_scope{build_scratch().defer_backend_for,
                          build_scratch().defer_backend_for};
            build_scratch().defer_backend_for = &pso;
            built = build_pipeline(src, pso, api);
        }
        if (built == S_OK) {
            const bool waits = unlocked.released() && m_build_pool.creation_waits();
            const bool listed = defer_backend_build(pso, waits);
            if (waits) m_build_pool.finish_at_creation(*pso.deferred);
            if (listed && unlocked.released()) m_build_pool.hold_back_creation();
        }
        if (built == S_OK && ::vitreo::graphics::frame_profile::enabled()) {
            u64 bytes = pso.capture->msl.size() + pso.per_vertex_msl.size() +
                        pso.adjacency_msl.size() + pso.statistics_fragment_msl.size();
            for (const CompiledShader* shader : {&*pso.vs, &*pso.ps, &*pso.cs}) {
                bytes += shader->msl.size() + shader->bytecode.size();
            }
            pso.counted_text_kb = bytes / 1024u;
            ::vitreo::graphics::frame_profile::adjust_live(
                "pso-text-KB", static_cast<i64>(pso.counted_text_kb));
        }
        m_builds_in_flight.fetch_sub(1, std::memory_order_relaxed);
    }
    // (c) Under it again. The device the call came through must still be
    // there for the caller to publish a child of it.
    if (device_serial == 0 ||
        find_serial<Device>(device, device_serial, Kind::Device) == nullptr) {
        return built == S_OK
                   ? refuse(E_INVALIDARG, "%s: the device was released during the build", api)
                   : built;
    }
    return built;
}

/// build_pipeline: the D3D12_CACHED_PIPELINE_STATE blob, read into @p cached.
u32 Frontend::read_cached_pipeline_blob(const PipelineSource& src,
                                        std::vector<u8>& cached, const char* api) {
    if (src.cached_blob != 0 && src.cached_size != 0) {
        cached.resize(static_cast<usize>(std::min<u64>(src.cached_size, 64)));
        if (m_memory.read_bytes(src.cached_blob, cached.data(), cached.size())
                .is_err()) {
            return refuse(E_INVALIDARG, "%s: CachedPSO blob is unreadable", api);
        }
        if (src.cached_size != kCachedPsoBytes ||
            std::memcmp(cached.data(), kCachedPsoMagic, 8) != 0) {
            // Measured (a05 pso "CachedPSO garbage blob").
            return refuse(E_INVALIDARG, "%s: CachedPSO blob (%llu bytes) is not one "
                                        "GetCachedBlob made", api,
                          static_cast<unsigned long long>(src.cached_size));
        }
        u32 version = 0;
        std::memcpy(&version, cached.data() + 8, 4);
        if (version != kCachedPsoVersion) {
            // Learn: a blob from another driver version.
            return refuse(D3D12_ERROR_DRIVER_VERSION_MISMATCH,
                          "%s: CachedPSO blob version %u, this driver's %u", api, version,
                          kCachedPsoVersion);
        }
    }
    return S_OK;
}

/// build_pipeline: the graphics state checks and the graphics stages.
u32 Frontend::compile_graphics_pipeline_stages(const PipelineSource& src,
                                               PipelineState& pso, bool mesh,
                                               std::vector<u8>& first_bytes,
                                               std::vector<u8>& second_bytes,
                                               const char* api) {
    // Known before the mesh shader is translated: a raster-emulated
    // mesh pipeline captures its primitives for pass C
    // (MeshStageLayout::raster_capture).
    const bool pixel_shader = src.ps != 0 && shader_present(src.ps);
    if (u32 error = graphics_desc_refusal(pso.graphics, mesh,
                                          caps().sample_counts_with_no_outputs, api);
        error != S_OK) {
        return error;
    }
    if (u32 error = validate_dual_source_blending(pso.graphics, api);
        error != S_OK) {
        return error;
    }
    if (!raster_state_valid(pso.graphics,
                            caps().conservative_rasterization_tier,
                            pixel_shader)) {
        const GraphicsState& g = pso.graphics;
        return refuse(E_INVALIDARG,
                      "%s: rasterizer state refused: ConservativeRaster %u (tier %u), "
                      "FillMode %u, topology type %u, PS %d, ForcedSampleCount %u, "
                      "DSVFormat %u, SampleDesc.Count %u",
                      api, g.conservative, caps().conservative_rasterization_tier,
                      g.fill_mode, g.topology_type, pixel_shader ? 1 : 0,
                      g.forced_sample_count, g.dsv_format, g.sample_count);
    }
    pso.raster.ps = raster_emulation_for(pso.graphics);
    pso.raster.active =
        pso.raster.ps.mode != ::vitreo::graphics::RasterEmulationMode::Off;
    if (pso.raster.active && !mesh) {
        // The input assembler's primitive; a geometry or domain shader's
        // is known after the lowering (the pixel shader is translated
        // again then if it differs).
        float width = 1.0f;
        const u32 type = pso.graphics.topology_type;
        pso.raster.ps.primitive = raster_primitive_for(
            pso.graphics, pso.raster.ps.mode,
            type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT  ? 1u
            : type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? 2u
                                                         : 3u,
            width);
        pso.raster.primitive = pso.raster.ps.primitive;
        if (!pixel_shader &&
            pso.raster.primitive != ::vitreo::graphics::RasterPrimitive::Triangle) {
            // Input-assembler lines or points with no pixel shader: a
            // forced sample count allows no depth-stencil view, so
            // nothing the rasterizer produces is observable (D3D11.3
            // 15.2: no pixel shader with depth and stencil off disables
            // rasterization; measured, d3d12_a66_c6_probe "crnops tir*":
            // CInvocations 0, PSInvocations 0), and conservative
            // rasterization defines no line or point coverage (the only
            // valid fill mode is SOLID, raster_state_valid; "crnops cr*"
            // count no clipper invocations on WARP either). The ordinary
            // rasterizer draws them: the same counts, and with a
            // depth-stencil view the depth of the plain line or point.
            pso.raster.active = false;
            pso.raster.ps.mode = ::vitreo::graphics::RasterEmulationMode::Off;
        }
    }
    if (mesh) {
        if (u32 error = compile_mesh_stages(src, pso, std::move(first_bytes),
                                            second_bytes, api);
            error != S_OK) {
            return error;
        }
        // The pixel shader below reads its split rows apart.
        build_scratch().primitive_split = pso.mesh.ms_layout->ps_primitive_split;
    } else if (u32 error = shared_shader(std::move(first_bytes),
                                         ::vitreo::graphics::ShaderStage::Vertex, pso.vs,
                                         api, pso.root, D3D12_SHADER_VISIBILITY_VERTEX);
               error != S_OK) {
        return error;
    }
    LogicOpVariant logic{};
    if (u32 error = logic_op_variant(pso.graphics, logic, api);
        error != S_OK) {
        return error;
    }
    // Lines straight from the input assembler (a geometry or domain
    // shader decides its own primitive); a pixel shader behind a mesh
    // shader reads its SV_PrimitiveID from the mesh shader.
    ShaderVariantOptions fragment_variant{};
    fragment_variant.primitive_id_varying = mesh;
    fragment_variant.color_output_mask = color_output_mask(pso.graphics);
    fragment_variant.dual_source_blending = dual_source_blending(pso.graphics);
    fragment_variant.single_sample = single_sample(pso.graphics);
    fragment_variant.line_barycentrics =
        pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE &&
        !(src.gs != 0 && shader_present(src.gs)) && !mesh;
    if (pso.raster.active) {
        CompiledShader ps;
        if (u32 error = compile_shader(
                std::move(second_bytes), ::vitreo::graphics::ShaderStage::Fragment, ps,
                api, pso.root.get(), D3D12_SHADER_VISIBILITY_PIXEL, &logic,
                &fragment_variant, &pso.raster.ps);
            error != S_OK) {
            return error;
        }
        pso.ps = std::move(ps);
    } else {
        const FragmentOptions options{fragment_variant.primitive_id_varying,
                                      fragment_variant.line_barycentrics,
                                      fragment_variant.dual_source_blending,
                                      fragment_variant.single_sample,
                                      fragment_variant.color_output_mask, logic};
        if (u32 error = shared_shader(std::move(second_bytes),
                                      ::vitreo::graphics::ShaderStage::Fragment, pso.ps,
                                      api, pso.root, D3D12_SHADER_VISIBILITY_PIXEL,
                                      &options);
            error != S_OK) {
            return error;
        }
    }
    // The pixel shader's inputs left no room for pass C's edge data
    // (raster_fragment_components): pass C writes it to the edge buffer.
    pso.raster.ps.edges_in_buffer = pso.ps->raster_edges_in_buffer;
    for (const auto& [shader, visibility, label] :
         {std::tuple{&*pso.vs, D3D12_SHADER_VISIBILITY_VERTEX, "VS"},
          std::tuple{&*pso.ps, D3D12_SHADER_VISIBILITY_PIXEL, "PS"},
          std::tuple{&*pso.mesh.ms, D3D12_SHADER_VISIBILITY_MESH, "MS"},
          std::tuple{&*pso.mesh.as, D3D12_SHADER_VISIBILITY_AMPLIFICATION, "AS"}}) {
        if (!root_covers(*pso.root, *shader, visibility)) {
            return refuse(E_INVALIDARG,
                          "%s: the root signature does not cover the %s's bindings", api,
                          label);
        }
    }
    // Stream output is known before the geometry lowering so a
    // D3D12_SO_NO_RASTERIZED_STREAM pipeline is not refused for lacking
    // an SV_Position the rasterizer will never read.
    if (src.stream_output_entries != 0 && !mesh) {
        if (u32 error = accept_stream_output(src, pso, api); error != S_OK) {
            return error;
        }
    }
    if (mesh && pso.ps->per_vertex_inputs != 0) {
        // GetAttributeAtVertex behind a mesh shader: the registers are
        // known once the pixel shader is translated; the mesh shader's
        // epilogue then writes each primitive's per-vertex copies
        // (MeshStageLayout::per_vertex_registers).
        pso.mesh.ms_layout.own().per_vertex_registers = pso.ps->per_vertex_inputs;
        CompiledShader ms;
        if (u32 error = compile_shader(pso.mesh.ms->bytecode, ::vitreo::graphics::ShaderStage::Mesh,
                                       ms, api, pso.root.get(),
                                       D3D12_SHADER_VISIBILITY_MESH, nullptr, nullptr,
                                       nullptr, &*pso.mesh.ms_layout,
                                       pso.mesh.payload_words);
            error != S_OK) {
            return error;
        }
        pso.mesh.ms = std::move(ms);
    }
    if (!mesh) {
        if (u32 error = lower_shader_stages(src, pso, api); error != S_OK) {
            return error;
        }
    }
    // Lines from a geometry shader (line strip output) or a domain
    // shader (isoline) are known only after the lowering: SV_Barycentrics'
    // third weight is then "guaranteed to be exactly 0.0" too (DXC wiki
    // SV_Barycentrics), so the pixel shader is translated again with it.
    const bool lowered_lines =
        (pso.geometry.active && pso.geometry.output_topology == 3u) ||
        (!pso.geometry.active && pso.tessellation.active &&
         pso.tessellation.output_primitive == 2u);
    const bool bary_lines = lowered_lines && !fragment_variant.line_barycentrics &&
                            pso.ps->present && reads_barycentrics(pso.ps->bytecode);
    // Raster emulation of the primitive the lowering found (a geometry
    // shader's lines, a domain shader's points): the pixel shader's
    // coverage test is that primitive's.
    const bool raster_primitive =
        pso.raster.active && pso.raster.primitive != pso.raster.ps.primitive;
    pso.raster.ps.primitive = pso.raster.primitive;
    if ((bary_lines || raster_primitive) && pso.ps->present) {
        if (bary_lines) fragment_variant.line_barycentrics = true;
        CompiledShader ps;
        if (u32 error = compile_shader(
                pso.ps->bytecode, ::vitreo::graphics::ShaderStage::Fragment, ps, api,
                pso.root.get(), D3D12_SHADER_VISIBILITY_PIXEL, &logic,
                &fragment_variant, pso.raster.active ? &pso.raster.ps : nullptr);
            error != S_OK) {
            return error;
        }
        pso.ps = std::move(ps);
    }
    return S_OK;
}

u32 Frontend::build_pipeline(const PipelineSource& src, PipelineState& pso,
                             const char* api) {
    const bool graphics = src.vs != 0 || src.ps != 0 || src.as != 0 ||
                          src.ms != 0 || src.ds != 0 || src.hs != 0 ||
                          src.gs != 0;
    if (pso.compute == graphics) {
        // A compute pipeline takes only CS; a graphics one no CS.
        return refuse(E_INVALIDARG,
                      pso.compute ? "%s: a compute pipeline with graphics stages"
                                  : "%s: a graphics pipeline with no graphics stage",
                      api);
    }
    // Views 1.. (build_view_pipelines) keep view 0's split.
    struct ViSplitScope {
        u32& slot;
        u32 saved;
        ~ViSplitScope() { slot = saved; }
    } vi_scope{build_scratch().vi_first, build_scratch().vi_first};
    // Only this pipeline's mesh linkage splits its pixel shader's rows.
    struct PrimitiveSplitScope {
        std::array<u8, 32>& slot;
        std::array<u8, 32> saved;
        ~PrimitiveSplitScope() { slot = saved; }
    } split_scope{build_scratch().primitive_split, build_scratch().primitive_split};
    build_scratch().primitive_split = {};
    if (graphics) {
        if (u32 error = read_view_instancing(src, pso, api); error != S_OK) {
            return error;
        }
        if (pso.view_instance_count > 1) {
            const bool mesh_stages = (src.as != 0 && shader_present(src.as)) ||
                                     (src.ms != 0 && shader_present(src.ms));
            build_scratch().vi_first = view_instancing_split(src, mesh_stages);
        }
        pso.vi_first = build_scratch().view_id != 0 || pso.view_instance_count > 1
                           ? build_scratch().vi_first
                           : kViLoop;
    } else if (src.view_instances != 0) {
        // View instancing is a graphics-pipeline feature.
        d3d12_diag("%s: VIEW_INSTANCING on a compute pipeline", api);
        return E_INVALIDARG;
    }
    // D3D12_CACHED_PIPELINE_STATE: a blob GetCachedBlob handed out. Checked
    // once the pipeline is built (its digest is the description's).
    std::vector<u8> cached;
    if (u32 error = read_cached_pipeline_blob(src, cached, api); error != S_OK) {
        return error;
    }
    // Measured (a05 pso "NodeMask 2", "Flags TOOL_DEBUG"): one node; and
    // no flag -- TOOL_DEBUG needs the developer tools (not installed, as on
    // WARP), DYNAMIC_DEPTH_BIAS / DYNAMIC_INDEX_BUFFER_STRIP_CUT the
    // OPTIONS16 / OPTIONS15 features this device reports unsupported.
    if (pso.node_mask > 1 || pso.flags != 0) {
        d3d12_diag("%s: NodeMask %u / Flags 0x%x refused", api, pso.node_mask,
                   pso.flags);
        return E_INVALIDARG;
    }
    // The shaders' bytes, then the root signature -- the one given, else the
    // one embedded in a shader (an RTS0 part; Learn, "Specifying root
    // signatures in HLSL") -- then the translation, which a 5.1 shader's
    // unbounded arrays size from the root signature.
    std::vector<u8> first_bytes;
    std::vector<u8> second_bytes;
    // A mesh pipeline (d3d12_pipeline_mesh.cpp): its first shader is the
    // mesh shader.
    const bool mesh = graphics && ((src.as != 0 && shader_present(src.as)) ||
                                   (src.ms != 0 && shader_present(src.ms)));
    const char* first_stage = graphics ? (mesh ? "MS" : "VS") : "CS";
    if (u32 error = read_shader_bytes(
            graphics ? (mesh ? src.ms : src.vs) : src.cs, first_bytes);
        error != S_OK) {
        return refuse(error, "%s: the %s bytecode was refused", api, first_stage);
    }
    if (graphics && src.ps != 0) {
        if (u32 error = read_shader_bytes(src.ps, second_bytes); error != S_OK) {
            return refuse(error, "%s: the PS bytecode was refused", api);
        }
    }
    // Learn: a graphics pipeline needs a vertex shader, a compute one a CS.
    if (first_bytes.empty()) {
        return refuse(E_INVALIDARG, "%s: no %s bytecode", api, first_stage);
    }
    if (src.root != 0) {
        // Looked up under the frontend lock (resolve_pipeline_root): this
        // may run outside it.
        if (!src.root_resolved || !src.root_live) {
            return refuse(E_INVALIDARG,
                          "%s: pRootSignature 0x%llx is not a live ID3D12RootSignature", api,
                          static_cast<unsigned long long>(src.root));
        }
        pso.root = src.root_layout;
    } else {
#if VITREO_D3D12_ROOT_SIGNATURE_PARSER
        for (const std::vector<u8>* bytes : {&first_bytes, &second_bytes}) {
            if (bytes->empty() || !fourcc_present(*bytes, "RTS0")) continue;
            RootSignatureDesc embedded{};
            if (parse_root_signature_blob_for_device(bytes->data(),
                                                     bytes->size(),
                                                     embedded) == S_OK &&
                validate_root_signature_for_device(embedded) == S_OK) {
                pso.root = make_root_layout(embedded);
                break;
            }
        }
#endif
        if (!pso.root) {
            return refuse(E_INVALIDARG,
                          "%s: pRootSignature is NULL and no shader embeds a valid RTS0 "
                          "root signature",
                          api);
        }
    }
    if (graphics) {
        if (u32 error = compile_graphics_pipeline_stages(src, pso, mesh, first_bytes,
                                                         second_bytes, api);
            error != S_OK) {
            return error;
        }
    } else {
        if (u32 error = shared_shader(std::move(first_bytes),
                                      ::vitreo::graphics::ShaderStage::Compute, pso.cs,
                                      api, pso.root, D3D12_SHADER_VISIBILITY_ALL);
            error != S_OK) {
            return error;
        }
        if (!root_covers(*pso.root, pso.cs, D3D12_SHADER_VISIBILITY_ALL)) {
            return refuse(E_INVALIDARG,
                          "%s: the root signature does not cover the CS's bindings", api);
        }
    }
    const u32 built = graphics ? finish_graphics_pipeline(pso, api)
                               : finish_compute_pipeline(pso, api);
    if (built != S_OK) return built;
    if (u32 error = build_view_pipelines(src, pso, api); error != S_OK) {
        return error;
    }
    pso.cache_digest = pipeline_digest(pso, src);
    if (!cached.empty()) {
        u64 digest = 0;
        std::memcpy(&digest, cached.data() + 16, 8);
        // Measured (a05 pso "CachedPSO from GetCachedBlob, different desc").
        if (digest != pso.cache_digest) {
            return refuse(E_INVALIDARG,
                          "%s: CachedPSO blob was made for another description", api);
        }
    }
    return S_OK;
}

u64 Frontend::pipeline_digest(const PipelineState& pso, const PipelineSource& src) {
    u64 h = fnv1a(&pso.compute, sizeof(pso.compute));
    for (const CompiledShader* shader :
         {&*pso.vs, &*pso.ps, &*pso.cs, &*pso.geometry.kernel,
          &*pso.tessellation.hull, &*pso.tessellation.domain_stage,
          &*pso.mesh.as, &*pso.mesh.ms}) {
        const std::vector<u8> bytes = shader->bytecode;
        const u64 size = bytes.size();
        h = fnv1a(&size, sizeof(size), h);
        h = fnv1a(bytes.data(), bytes.size(), h);
    }
    if (src.root_live) {
        h = fnv1a(&src.root_blob_hash, sizeof(src.root_blob_hash), h);
    }
    h = fnv1a(&pso.node_mask, sizeof(pso.node_mask), h);
    h = fnv1a(&pso.flags, sizeof(pso.flags), h);
    if (pso.compute) return h;
    const GraphicsState& g = pso.graphics;
    const auto mix = [&h](const auto& value) { h = fnv1a(&value, sizeof(value), h); };
    mix(g.alpha_to_coverage);
    mix(g.independent_blend);
    for (const auto& b : g.blend) {
        mix(b.blend_enable); mix(b.logic_op_enable);
        // As the UINTs of the description: programs keep the digest.
        for (const u32 value : {b.src_blend, b.dest_blend, b.blend_op, b.src_blend_alpha,
                                b.dest_blend_alpha, b.blend_op_alpha, b.logic_op, b.write_mask}) {
            mix(value);
        }
    }
    mix(g.sample_mask); mix(g.fill_mode); mix(g.cull_mode); mix(g.front_ccw);
    mix(g.depth_bias); mix(g.depth_bias_clamp); mix(g.slope_scaled_depth_bias);
    mix(g.depth_clip); mix(g.multisample); mix(g.antialiased_line); mix(g.narrow_quad_line);
    mix(g.forced_sample_count); mix(g.conservative); mix(g.depth_enable);
    mix(g.depth_write_mask); mix(g.depth_func); mix(g.stencil_enable);
    mix(g.stencil_read_mask); mix(g.stencil_write_mask); mix(g.front);
    mix(g.back); mix(g.depth_bounds_test);
    for (const auto& e : g.input_layout) {
        h = fnv1a(e.semantic.data(), e.semantic.size(), h);
        mix(e.semantic_index); mix(e.format); mix(e.input_slot);
        mix(e.aligned_offset); mix(e.slot_class); mix(e.step_rate);
    }
    mix(g.strip_cut); mix(g.topology_type); mix(g.num_render_targets);
    mix(g.rtv_formats); mix(g.dsv_format); mix(g.sample_count);
    mix(g.sample_quality);
    mix(pso.stream_output.active);
    mix(pso.stream_output.rasterized_stream);
    mix(pso.stream_output.strides);
    mix(pso.stream_output.stream_slots);
    for (const auto& entry : pso.stream_output.entries) {
        mix(entry.stream);
        mix(entry.slot);
        mix(entry.start_component);
        mix(entry.component_count);
        mix(entry.dst_dword);
        mix(entry.output_register);
        mix(entry.gap);
    }
    return h;
}

void Frontend::create_graphics_pipeline_state(
    Marshaler& m, Device& device, usize first,
    std::unique_ptr<PipelineState>* capture) {
    // CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *,
    //     REFIID riid, void **ppPipelineState).
    constexpr const char* api = "ID3D12Device::CreateGraphicsPipelineState";
    const GuestAddr desc = m.arg_ptr(first);
    const GuestAddr out = m.arg_ptr(first + 2);
    PipelineSource src{};
    PipelineRefusalScope report(*this, m, api);
    if (out != 0) (void)write_pointer(out, 0);
    if (desc == 0) {
        m.set_return(refuse(E_INVALIDARG, "%s: pDesc is NULL", api));
        return;
    }
    const auto& l = layout::D3D12_GRAPHICS_PIPELINE_STATE_DESC[m_is_64bit];
    report.desc = desc;
    report.desc_size = l.size;
    report.src = &src;
    auto pso = std::make_unique<PipelineState>();
    pso->device = device.address;
    GraphicsState& state = pso->graphics;
    (void)read_pointer(desc + l.pRootSignature, src.root);
    src.vs = desc + l.VS;
    src.ps = desc + l.PS;
    src.ds = desc + l.DS;
    src.hs = desc + l.HS;
    src.gs = desc + l.GS;
    (void)read_pointer(desc + l.StreamOutput_pSODeclaration, src.so_declaration);
    src.stream_output_entries = read_u32(desc + l.StreamOutput_NumEntries);
    (void)read_pointer(desc + l.StreamOutput_pBufferStrides, src.so_strides);
    src.so_num_strides = read_u32(desc + l.StreamOutput_NumStrides);
    src.so_rasterized_stream = read_u32(desc + l.StreamOutput_RasterizedStream);
    read_blend(*this, desc + l.BlendState, state);
    state.sample_mask = read_u32(desc + l.SampleMask);
    read_rasterizer(*this, desc + l.RasterizerState, state);
    read_depth_stencil(*this, desc + l.DepthStencilState, false, state);
    GuestAddr elements = 0;
    (void)read_pointer(desc + l.InputLayout_pInputElementDescs, elements);
    report.input_elements = elements;
    report.input_element_count = read_u32(desc + l.InputLayout_NumElements);
    if (u32 error = read_input_layout(
            m, elements, read_u32(desc + l.InputLayout_NumElements), state);
        error != S_OK) {
        m.set_return(error);
        return;
    }
    state.strip_cut = read_u32(desc + l.IBStripCutValue);
    state.topology_type = read_u32(desc + l.PrimitiveTopologyType);
    state.num_render_targets = read_u32(desc + l.NumRenderTargets);
    for (u32 index = 0; index < 8; ++index) {
        state.rtv_formats[index] = read_u32(desc + l.RTVFormats + index * 4);
    }
    state.dsv_format = read_u32(desc + l.DSVFormat);
    state.sample_count = read_u32(desc + l.SampleDesc_Count);
    state.sample_quality = read_u32(desc + l.SampleDesc_Quality);
    pso->node_mask = read_u32(desc + l.NodeMask);
    (void)read_pointer(desc + l.CachedPSO_pCachedBlob, src.cached_blob);
    (void)read_pointer(desc + l.CachedPSO_CachedBlobSizeInBytes,
                       src.cached_size);
    pso->flags = read_u32(desc + l.Flags);
    if (u32 error = build_pipeline_unlocked(src, *pso, api); error != S_OK) {
        m.set_return(error);
        return;
    }
    if (capture != nullptr) {
        // ID3D12PipelineLibrary's Load*: the library decides what to hand
        // out.
        *capture = std::move(pso);
        m.set_return(S_OK);
        return;
    }
    if (out == 0) {
        m.set_return(S_FALSE);
        return;
    }
    m.set_return(return_new_object(std::move(pso), m.arg_ptr(first + 1), out,
                                   m_lock.mode() == FrontendRwLock::Mode::Shared));
}

namespace {

/// Each component's bits of a renderable UINT format (the D3D11 frontend's
/// uint_component_masks); false for any other format.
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
    case PixelFormat::RGBA16Uint: return set(0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu);
    case PixelFormat::R32Uint: return set(~0u, 0, 0, 0);
    case PixelFormat::RG32Uint: return set(~0u, ~0u, 0, 0);
    case PixelFormat::RGBA32Uint: return set(~0u, ~0u, ~0u, ~0u);
    case PixelFormat::RGB10A2Uint: return set(0x3FFu, 0x3FFu, 0x3FFu, 0x3u);
    default: masks = {}; return false;
    }
}

}  // namespace

u32 Frontend::logic_op_variant(const GraphicsState& state, LogicOpVariant& out,
                               const char* api) {
    // D3D12_RENDER_TARGET_BLEND_DESC::LogicOp is that target's operation.
    // Learn (D3D12_BLEND_DESC::IndependentBlendEnable): false uses only
    // RenderTarget[0], so every bound UINT target shares that one op. True
    // uses each target's description, so each bound UINT target keeps the
    // LogicOp in its own description. A logic op excludes blending on that
    // target (measured, a05 pso "LogicOp and BlendEnable both") and applies
    // only to a renderable UINT format (D3D11.3 17.7.1). Metal has no logic
    // ops: the pixel shader performs that target's op through framebuffer
    // fetch.
    out = LogicOpVariant{};
    bool any = false;
    for (u32 index = 0; index < 8; ++index) {
        const RenderTargetBlend& b =
            state.independent_blend ? state.blend[index] : state.blend[0];
        if (!b.logic_op_enable) continue;
        if (b.blend_enable || b.logic_op > D3D12_LOGIC_OP_OR_INVERTED) {
            return refuse(E_INVALIDARG,
                          "%s: RenderTarget[%u] LogicOpEnable with %s", api,
                          state.independent_blend ? index : 0u,
                          b.blend_enable ? "BlendEnable" : "an invalid LogicOp");
        }
        if (index >= state.num_render_targets ||
            state.rtv_formats[index] == DXGI_FORMAT_UNKNOWN) {
            continue;
        }
        if (!uint_component_masks(
                ::vitreo::graphics::pixel_format_from_dxgi(state.rtv_formats[index]),
                out.component_masks[index])) {
            return refuse(E_INVALIDARG,
                          "%s: a logic op on RTVFormats[%u] %u, which is not a renderable "
                          "UINT format",
                          api, index, state.rtv_formats[index]);
        }
        if (!caps().logic_ops) {
            unimplemented(api, "logic ops without framebuffer fetch");
            return E_INVALIDARG;
        }
        if (any && b.logic_op != out.op) out.per_target = true;
        if (!any) out.op = b.logic_op;
        any = true;
        out.ops[index] = b.logic_op;
        out.targets |= 1u << index;
    }
    return S_OK;
}

namespace {

void apply_color_state(const GraphicsState& state, bool has_pixel_shader,
                       ::vitreo::graphics::BackendPipelineDesc& desc) {
    for (u32 index = 0; index < 8; ++index) {
        desc.color_formats[index] =
            index < state.num_render_targets
                ? ::vitreo::graphics::pixel_format_from_dxgi(state.rtv_formats[index])
                : ::vitreo::graphics::PixelFormat::Unknown;
    }
    desc.color_format = desc.color_formats[0];
    desc.depth_format =
        state.dsv_format != DXGI_FORMAT_UNKNOWN
            ? texture_format_for(state.dsv_format,
                                 D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
            : ::vitreo::graphics::PixelFormat::Unknown;
    desc.depth_attachment = state.dsv_format != DXGI_FORMAT_UNKNOWN;
    desc.sample_count = std::max(1u, state.sample_count);
    desc.alpha_to_coverage = state.alpha_to_coverage;
    desc.attachmentless = no_color_formats(state) &&
                          state.dsv_format == DXGI_FORMAT_UNKNOWN;
    desc.independent_blend_enabled = state.independent_blend;
    for (u32 index = 0; index < 8; ++index) {
        const RenderTargetBlend& b =
            state.blend[state.independent_blend ? index : 0];
        desc.blend_enabled_targets[index] = b.blend_enable;
        desc.source_blends[index] = blend_factor(b.src_blend);
        desc.destination_blends[index] = blend_factor(b.dest_blend);
        desc.blend_operations[index] = blend_op(b.blend_op);
        desc.source_blends_alpha[index] = blend_factor(b.src_blend_alpha);
        desc.destination_blends_alpha[index] = blend_factor(b.dest_blend_alpha);
        desc.blend_operations_alpha[index] = blend_op(b.blend_op_alpha);
        desc.color_write_masks[index] = b.write_mask & 0xFu;
    }
    if (!has_pixel_shader && dual_source_blending(state)) {
        // The PSO may omit a pixel shader entirely. There are no fragment
        // outputs to blend or write, while depth/stencil may still run.
        desc.blend_enabled_targets[0] = false;
        desc.color_write_masks[0] = 0;
    }
    desc.blend_enabled = desc.blend_enabled_targets[0];
    desc.source_blend = desc.source_blends[0];
    desc.destination_blend = desc.destination_blends[0];
    desc.blend_operation = desc.blend_operations[0];
    desc.source_blend_alpha = desc.source_blends_alpha[0];
    desc.destination_blend_alpha = desc.destination_blends_alpha[0];
    desc.blend_operation_alpha = desc.blend_operations_alpha[0];
    desc.color_write_mask = desc.color_write_masks[0];
}

struct FlatCompiled {
    u32 hr{S_OK};
    /// Set when hr is E_NOTIMPL: the UNIMPLEMENTED case.
    /// The translator's own reason when the emulation cannot lower the
    /// shader (empty for none): logged as the UNIMPLEMENTED case.
    std::string unimplemented_case;
    ::vitreo::graphics::DxbcToSpirvResult spirv;
};

void guard_flat_stage(const ::vitreo::graphics::DxbcContainer& container,
                      ::vitreo::graphics::DxbcTranslationOptions& options) {
    if (table_translation(container)) return;
    options.guard_constant_buffers = true;
    options.guard_buffer_bounds = true;
    options.typed_buffer_bias = true;
}

FlatCompiled compile_flat(std::vector<u8> bytecode, ::vitreo::graphics::ShaderStage stage,
                          ::vitreo::graphics::DxbcTranslationOptions options,
                          CompiledShader& out, const char* api,
                          const RootLayout* root) {
    FlatCompiled built;
    out = CompiledShader{};
    out.bytecode = bytecode;
    if (fourcc_present(bytecode, "DXIL")) {
        unimplemented(api, "DXIL");
        built.hr = E_INVALIDARG;
        return built;
    }
    u32 total_size = 0;
    if (bytecode.size() >= 32) {
        std::memcpy(&total_size, bytecode.data() + 24, 4);
    }
    if (bytecode.size() < 32 ||
        std::memcmp(bytecode.data(), "DXBC", 4) != 0 ||
        total_size > bytecode.size()) {
        d3d12_diag("%s: not a whole DXBC container", api);
        built.hr = E_INVALIDARG;
        return built;
    }
    if (!::vitreo::graphics::dxbc_container_verified(bytecode.data(),
                                           bytecode.size())) {
        d3d12_diag("%s: DXBC container hash mismatch", api);
        built.hr = E_FAIL;
        return built;
    }
    const auto container =
        ::vitreo::graphics::parse_dxbc(bytecode.data(), bytecode.size());
    if (!container.valid() || !container.is_sm4_plus() ||
        container.stage != stage) {
        d3d12_diag("%s: bytecode is not a DXBC shader of the stage", api);
        built.hr = E_INVALIDARG;
        return built;
    }
    out.set_declarations(container.binding_declarations);
    // A draw binds the side buffers that the pipeline's own vertex shader reads
    // (drop_unread_side_slots) for its capture too: both leave out the same
    // guards.
    if (stage == ::vitreo::graphics::ShaderStage::Vertex) {
        add_root_descriptors(root, D3D12_SHADER_VISIBILITY_VERTEX, options);
    }
    const bool tables = needs_descriptor_tables(container);
    if (tables) {
        if (u32 error = configure_descriptor_bindings(container, root, out,
                                                      options, api);
            error != S_OK) {
            built.hr = error;
            return built;
        }
    }
    options.uavs_in_every_stage = true;  // D3D12: UAVs in all stages
    options.typed_uav_uint_views = true;  // Replayer::bind_view
    built.spirv = ::vitreo::graphics::translate_dxbc_to_spirv(container, options);
    if (!built.spirv.valid()) {
        // A program the spec calls invalid is the caller's error; anything
        // else is a gap of the emulation, named by the translator.
        if (built.spirv.invalid_program) {
            d3d12_diag("%s: invalid shader program: %s", api,
                       built.spirv.failure.c_str());
            built.hr = E_INVALIDARG;
            return built;
        }
        built.hr = E_NOTIMPL;
        built.unimplemented_case = built.spirv.failure.empty()
                                       ? std::string("the shader translation failed")
                                       : built.spirv.failure;
        return built;
    }
    out.uav_counter_registers = built.spirv.uav_counter_registers;
    out.uav_counter_spaces = built.spirv.uav_counter_spaces;
    out.typed_uav_atomics = built.spirv.uses_typed_uav_atomics;
    note_uint_view_uavs(out, built.spirv, options);
    out.cb_values.assign(out.declarations.size(), 0u);
    for (usize index = 0; index < out.declarations.size(); ++index) {
        const auto& declaration = out.declarations[index];
        if (declaration.register_class !=
                ::vitreo::graphics::DxbcRegisterClass::ConstantBuffer ||
            declaration.name.empty()) {
            continue;
        }
        for (const auto& cb : container.constant_buffers) {
            if (cb.name != declaration.name) continue;
            u32 end = 0;
            for (const auto& variable : cb.variables) {
                end = std::max(end, variable.offset + variable.size);
            }
            out.cb_values[index] = (end + 3u) / 4u;
        }
    }
    const ::vitreo::graphics::ShaderStage msl_stage =
        built.spirv.stage == ::vitreo::graphics::ShaderStage::Compute
            ? ::vitreo::graphics::ShaderStage::Compute
            : stage;
    ::vitreo::graphics::MslCompileOptions msl{};
    if (tables) {
        finish_register_counts(out, built.spirv, options);
        argument_buffer_options(out, msl);
    }
    if (built.spirv.uses_typed_uav_atomics) msl.msl_version = 30100u;
    msl.precise_without_helpers = true;
    msl.fp_contract_off = false;
    msl.gpu_division = true;
    const auto compiled = ::vitreo::graphics::compile_spirv_to_msl(
        built.spirv.spirv.data(), built.spirv.spirv.size(), msl_stage, msl);
    if (!compiled.valid()) {
        built.hr = E_NOTIMPL;
        built.unimplemented_case =
            std::string("SPIRV-Cross could not emit MSL for the lowered ") +
            (stage == ::vitreo::graphics::ShaderStage::Hull     ? "hull shader"
             : stage == ::vitreo::graphics::ShaderStage::Domain ? "domain shader"
             : stage == ::vitreo::graphics::ShaderStage::Geometry
                 ? "geometry shader"
                 : "vertex capture") +
            (compiled.failure.empty() ? std::string() : ": " + compiled.failure);
        return built;
    }
    out.present = true;
    std::string text = compiled.msl_text();
    if (tables) {
        retarget_lowered_buffers(text, options.capture_vertex_outputs_to_buffer);
        out.msl = std::move(text);
    } else {
        out.msl = SharedText(std::move(text), compiled.stored_msl);
    }
    out.threads_x = std::max(1u, compiled.workgroup_size_x);
    out.threads_y = std::max(1u, compiled.workgroup_size_y);
    out.threads_z = std::max(1u, compiled.workgroup_size_z);
    const auto contract = ::vitreo::graphics::dxbc_math_contract(container);
    out.math_mode = contract.requires_safe_math()
                        ? ::vitreo::graphics::BackendMathMode::Safe
                        : ::vitreo::graphics::BackendMathMode::Relaxed;
    if (!tables) {
        out.registers.cbv_slots =
            register_high_water(built.spirv.cbuffer_bindings);
        out.registers.srv_slots =
            register_high_water(built.spirv.texture_bindings);
        out.registers.sampler_slots =
            register_high_water(built.spirv.sampler_bindings);
    }
    return built;
}

/// What a raster-emulation pass C needs besides the record layout.
struct RasterPassRequest {
    ::vitreo::graphics::RasterEmulationSource source{};
    std::array<::vitreo::graphics::RasterVarying, 32> modes{};
    /// source.edges_in_buffer: where each pass-C vertex MSL's edge kernel
    /// goes (PipelineState::RasterProgram::edge_kernel_msl).
    decltype(PipelineState::RasterProgram::edge_kernel_msl)* edge_kernels{nullptr};
};


/// The pixel shader's interpolation of each register, as pass C places it.
[[nodiscard]] std::array<::vitreo::graphics::RasterVarying, 32> raster_varyings(
    const CompiledShader& ps) {
    std::array<::vitreo::graphics::RasterVarying, 32> modes{};
    for (usize reg = 0; reg < modes.size(); ++reg) {
        const u8 m = ps.input_interpolation[reg];
        modes[reg] = m == 1u ? ::vitreo::graphics::RasterVarying::Constant
                     : (m == 4u || m == 5u || m == 7u)
                         ? ::vitreo::graphics::RasterVarying::NoPerspective
                         : ::vitreo::graphics::RasterVarying::Perspective;
    }
    return modes;
}

/// Pass-through vertex MSL for a geometry or domain output signature.
/// Empty when the rasterized stream has no SV_Position. @p raster_stream
/// is 0 for a domain shader. With @p raster, the raster-emulation pass C
/// over the same records instead.
///
/// SV_CullDistance needs each primitive's vertices together: a geometry
/// expansion has them; a domain shader's dense records are then drawn
/// NON-indexed, the pass-through reading the tessellator's index list at t1
/// (@p through_index_list reports it; @p primitive_vertices is the
/// tessellator's output primitive).
[[nodiscard]] std::string passthrough_for(
    const ::vitreo::graphics::DxbcContainer& container, u32 raster_stream,
    u32 vertices_per_invocation, bool dense, bool& writes_viewport,
    const char*& refusal, u32 primitive_vertices = 0,
    bool* through_index_list = nullptr,
    const RasterPassRequest* raster = nullptr, u32 per_vertex = 0,
    bool force_index_list = false) {
    writes_viewport = false;
    refusal = nullptr;
    bool culls = false;
    std::vector<::vitreo::graphics::GsPassthroughOutput> outputs;
    for (const auto& element : container.output_signature) {
        const u32 sv = element.system_value_type;
        const bool delivered = element.stream == raster_stream;
        culls |= delivered && sv == D3D_NAME_CULL_DISTANCE;
        auto same = std::find_if(outputs.begin(), outputs.end(),
                                 [&](const ::vitreo::graphics::GsPassthroughOutput& o) {
                                     return o.register_num == element.register_num;
                                 });
        if (same == outputs.end()) {
            ::vitreo::graphics::GsPassthroughOutput output{};
            output.register_num = element.register_num;
            output.component_type = element.component_type;
            output.delivered = false;
            outputs.push_back(output);
            same = std::prev(outputs.end());
        }
        if (!delivered) continue;
        if (!same->delivered) same->component_type = element.component_type;
        same->delivered = true;
        writes_viewport |= sv == D3D_NAME_VIEWPORT_ARRAY_INDEX;
        if (sv == D3D_NAME_POSITION) same->is_position = true;
        if (sv == D3D_NAME_CLIP_DISTANCE || sv == D3D_NAME_CULL_DISTANCE ||
            sv == D3D_NAME_RENDER_TARGET_ARRAY_INDEX ||
            sv == D3D_NAME_VIEWPORT_ARRAY_INDEX) {
            for (u32 component = 0; component < 4; ++component) {
                if ((element.component_mask & (1u << component)) != 0u) {
                    same->component_system_values[component] =
                        static_cast<u8>(sv);
                }
            }
        }
    }
    if (through_index_list != nullptr) *through_index_list = false;
    if (raster != nullptr) {
        // Pass C sees each triangle whole but does not evaluate
        // SV_CullDistance; refuse rather than rasterize a culled primitive.
        if (culls) {
            refusal = "SV_CullDistance with the raster-emulation pass "
                      "(conservative or target-independent rasterization)";
            return {};
        }
        // Pass C reads each primitive's records together: GetAttributeAtVertex
        // copies come from them in D3D vertex order.
        ::vitreo::graphics::RasterEmulationSource source = raster->source;
        source.per_vertex_registers = per_vertex;
        std::string msl = ::vitreo::graphics::generate_raster_emulation_vertex_msl(
            outputs, source, raster->modes);
        if (!msl.empty() && source.edges_in_buffer && raster->edge_kernels != nullptr) {
            (*raster->edge_kernels)[msl] =
                ::vitreo::graphics::generate_raster_emulation_edge_kernel_msl(outputs, source,
                                                                    raster->modes);
        }
        return msl;
    }
    const bool index_list = dense && (culls || per_vertex != 0 || force_index_list);
    if (through_index_list != nullptr) *through_index_list = index_list;
    return ::vitreo::graphics::generate_gs_passthrough_vertex_msl(
        outputs, vertices_per_invocation, /*fixed_function_push=*/true, dense,
        primitive_vertices, index_list, per_vertex);
}


}  // namespace

u32 Frontend::capture_vertex_shader(PipelineState& pso, const char* api) {
    ShaderKey key{};
    key.stage = ::vitreo::graphics::ShaderStage::Vertex;
    key.capture = true;
    key.view_id = pso.view_id;
    key.bytecode = pso.vs->bytecode;
    key.root = pso.root;
    return m_shared_shaders.share(std::move(key), pso.capture, [&](CompiledShader& shader) {
        ::vitreo::graphics::DxbcTranslationOptions options{};
        options.view_id = pso.view_id;
        guard_flat_stage(parse_kept(pso.vs->bytecode), options);
        options.capture_vertex_outputs_to_buffer = true;
        FlatCompiled built =
            compile_flat(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex, options,
                         shader, api, pso.root.get());
        if (built.hr != S_OK) {
            if (!built.unimplemented_case.empty()) {
                unimplemented(api, built.unimplemented_case.c_str());
            }
            return built.hr;
        }
        if (!built.spirv.captures_vertex_outputs || built.spirv.capture_registers.empty()) {
            unimplemented(api, "the vertex shader cannot be captured");
            return static_cast<u32>(E_NOTIMPL);
        }
        shader.capture_registers = std::move(built.spirv.capture_registers);
        return static_cast<u32>(S_OK);
    });
}

/// D3D11.3 (Primitive Topologies) / Learn ("Primitive Topologies"): the
/// adjacent vertices of an adjacency topology are visible only to a
/// geometry shader; with none the primitive draws without them. Every
/// vertex still runs the vertex shader (measured, d3d12_a66_c6_probe
/// "adj *": VSInvocations and vs_adj's own count 12 of 12). The draw
/// captures the vertex shader and draws this pass-through over the
/// non-adjacent vertices' record ids (Replayer::draw_lowered).
u32 Frontend::ensure_vertex_replay(PipelineState& pso) {
    // Parallel-replay workers reach this at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    constexpr const char* api = "ExecuteCommandLists";
    if (!pso.adjacency_msl.empty()) return S_OK;
    if (pso.adjacency_tried) return E_NOTIMPL;
    pso.adjacency_tried = true;
    const u32 vertices =
        pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE       ? 2u
        : pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ? 3u
                                                                               : 0u;
    if (vertices == 0) return E_INVALIDARG;
    struct ViewIdScope {
        u32& value;
        u32 saved;
        ~ViewIdScope() { value = saved; }
    } scope{build_scratch().view_id, build_scratch().view_id};
    build_scratch().view_id = pso.view_id;
    const auto container = parse_kept(pso.vs->bytecode);
    if (!pso.capture->present) {
        if (u32 error = capture_vertex_shader(pso, api); error != S_OK) return error;
    }
    bool viewport = false;
    bool through = false;
    const char* refusal = nullptr;
    std::string msl = passthrough_for(container, 0, 0, /*dense=*/true, viewport, refusal,
                                      vertices, &through, nullptr, 0,
                                      /*force_index_list=*/true);
    if (refusal != nullptr) {
        unimplemented(api, refusal);
        return E_NOTIMPL;
    }
    if (msl.empty() || !through) {
        unimplemented(api, "an adjacency draw whose vertex outputs cannot be passed through");
        return E_NOTIMPL;
    }
    pso.adjacency_msl = std::move(msl);
    if (pso.per_vertex_primitive == 0) pso.per_vertex_primitive = vertices;
    if (!(*pso.lowered_clip)[0].valid) {
        pso.lowered_clip.own()[0] =
            ::vitreo::graphics::stats_clip_layout_of(container.output_signature, pso.capture->capture_registers, 0);
    }
    return S_OK;
}

namespace {

/// lower_shader_stages: target-independent / conservative rasterization of
/// the primitive that reaches the rasterizer (@p vertices: 1 point, 2 line,
/// 3 triangle): what pass C draws for it (raster_primitive_for).
u32 lower_raster_shape(PipelineState& pso, u32 vertices, RasterPassRequest& request,
                       const char* api) {
    if (!pso.raster.active) return S_OK;
    if (vertices < 1 || vertices > 3) {
        return refuse(E_INVALIDARG,
                      "%s: raster emulation of a primitive of %u vertices (topology "
                      "type %u)",
                      api, vertices, pso.graphics.topology_type);
    }
    if (vertices < 3 && pso.raster.ps.mode == ::vitreo::graphics::RasterEmulationMode::Conservative) {
        // Measured: the runtime refuses conservative rasterization of
        // a geometry shader's or a domain shader's lines (and of IA
        // lines and points, raster_state_valid).
        d3d12_diag("%s: conservative rasterization of lines or points", api);
        return E_INVALIDARG;
    }
    float width = 1.0f;
    request.source.primitive =
        raster_primitive_for(pso.graphics, pso.raster.ps.mode, vertices, width);
    request.source.primitive_vertices = vertices;
    request.source.line_width = width;
    pso.raster.primitive = request.source.primitive;
    return S_OK;
}

u32 fail_lower(const FlatCompiled& built, const char* api) {
    if (!built.unimplemented_case.empty()) {
        unimplemented(api, built.unimplemented_case.c_str());
    }
    return built.hr;
}

u32 read_lowered_stage(Frontend& frontend, GuestAddr bytecode,
                       std::vector<u8>& bytes, const char* api) {
    if (u32 error = frontend.read_shader_bytes(bytecode, bytes); error != S_OK) {
        return error;
    }
    if (bytes.empty()) {
        return refuse(E_INVALIDARG, "%s: a lowered stage has no bytecode", api);
    }
    return static_cast<u32>(S_OK);
}

/// The input registers (a bit each) whose value is the same for every vertex
/// of an instance: SV_InstanceID and the elements of per-instance slots.
u32 instance_rate_inputs(const ::vitreo::graphics::DxbcContainer& container,
                         const std::vector<InputElement>& layout) {
    u32 instance = 0;
    u32 vertex = 0;
    for (const auto& input : container.input_signature) {
        if (input.register_num >= 32u) continue;
        const bool per_instance =
            input.system_value_type == D3D_NAME_INSTANCE_ID ||
            (input.system_value_type == 0u &&
             std::ranges::any_of(layout, [&](const InputElement& element) {
                 return element.slot_class == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA &&
                        element.semantic_index == input.semantic_index &&
                        semantic_equal(element.semantic, input.semantic_name);
             }));
        (per_instance ? instance : vertex) |= 1u << input.register_num;
    }
    return instance & ~vertex;
}

/// lower_shader_stages with no hull and no geometry shader.
u32 lower_vertex_stage_only(Frontend& frontend, PipelineState& pso,
                            RasterPassRequest& raster_request, const char* api) {
    // Vertex-shader stream output captures that shader's outputs. There
    // is no geometry or hull stage to lower. A raster-emulated pipeline
    // captures them for its pass C, and so does a vertex shader that
    // writes SV_CullDistance (PipelineState::vertex_cull).
    const u32 per_vertex = pso.ps->per_vertex_inputs;
    // ViewInstancingTier 3 with a vertex shader that does not read
    // SV_ViewID: it runs once (a capture), and each view draws the
    // captured vertices through the pass-through (per_vertex_msl, with
    // no per-vertex copies).
    const bool vi_replay = pso.vi_first == kViRaster &&
                           pso.graphics.topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    const bool ordinary_draw = !pso.stream_output.active && !pso.raster.active &&
                               per_vertex == 0 && !vi_replay;
    {
        const auto container = parse_kept(pso.vs->bytecode);
        pso.vertex_cull.active = std::any_of(
            container.output_signature.begin(),
            container.output_signature.end(), [](const auto& element) {
                return element.system_value_type == D3D_NAME_CULL_DISTANCE;
            });
        if (ordinary_draw && pso.vertex_cull.active &&
            switches::d3d12::d3d12_prove_trivial_vertex_cull.enabled() &&
            ::vitreo::graphics::vertex_cull_distances_never_reject(container)) {
            pso.vertex_cull.active = false;
        }
        if (ordinary_draw && pso.vertex_cull.active) {
            pso.vertex_cull.instance_invariant.store(
                ::vitreo::graphics::vertex_cull_distances_constant_per_instance(
                    container, instance_rate_inputs(container, pso.graphics.input_layout)),
                std::memory_order_relaxed);
        }
    }
    if (ordinary_draw && !pso.vertex_cull.active) {
        return S_OK;
    }
    if (pso.vertex_cull.active && (per_vertex != 0 || vi_replay) && !pso.raster.active) {
        // Both draw the capture through one pass-through of their own.
        unimplemented(api, "a vertex shader writing SV_CullDistance with "
                           "GetAttributeAtVertex or view instancing tier 3");
        return E_NOTIMPL;
    }
    // With vertex-shader stream output, the draw records the streams
    // first and then rasterizes stream 0 through the pass-through (or
    // pass C) below, from a capture of its own.
    const u32 per_vertex_primitive =
        pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT  ? 1u
        : pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? 2u
        : pso.graphics.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE
            ? 3u
            : 0u;
    if (per_vertex != 0 && !pso.raster.active && per_vertex_primitive == 0) {
        // PATCH without a hull shader
        return refuse(E_INVALIDARG,
                      "%s: GetAttributeAtVertex with topology type %u and no hull shader",
                      api, pso.graphics.topology_type);
    }
    if (u32 error = lower_raster_shape(pso, per_vertex_primitive, raster_request, api);
        error != S_OK) {
        return error;
    }
    if (u32 error = frontend.capture_vertex_shader(pso, api); error != S_OK) return error;
    pso.stream_output.registers = pso.capture->capture_registers;
    if (pso.raster.active) {
        // Pass C reads the captured records through the draw's
        // primitive-assembled record ids.
        const auto container = parse_kept(pso.vs->bytecode);
        std::vector<u32> registers;
        for (const auto& element : container.output_signature) {
            if (std::find(registers.begin(), registers.end(),
                          element.register_num) == registers.end()) {
                registers.push_back(element.register_num);
            }
        }
        std::sort(registers.begin(), registers.end());
        bool viewport = false;
        const char* refusal = nullptr;
        pso.raster.clip.own() = ::vitreo::graphics::stats_clip_layout_of(
            container.output_signature, pso.capture->capture_registers, 0);
        if (registers == pso.capture->capture_registers) {
            pso.raster.vertex_msl =
                passthrough_for(container, 0, 0, /*dense=*/false, viewport,
                                refusal, 0, nullptr, &raster_request,
                                per_vertex);
        }
        if (refusal != nullptr) {
            unimplemented(api, refusal);
            return E_NOTIMPL;
        }
        if (pso.raster.vertex_msl.empty()) {
            unimplemented(api, "the vertex shader's outputs cannot be "
                               "drawn by the raster emulation");
            return E_NOTIMPL;
        }
    } else if (pso.vertex_cull.active) {
        // Pass C reads the records through the draw's list of assembled
        // record ids, a whole primitive of the PSO's topology type at a
        // time, and culls it (generate_gs_passthrough_vertex_msl,
        // records_through_index_list).
        const u32 type = pso.graphics.topology_type;
        const u32 vertices =
            type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT  ? 1u
            : type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? 2u
            : type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE ? 3u
                                                             : 0u;
        if (vertices == 0) {
            return refuse(E_INVALIDARG,
                          "%s: SV_CullDistance with topology type %u and no hull shader",
                          api, type);
        }
        const auto container = parse_kept(pso.vs->bytecode);
        std::vector<u32> registers;
        for (const auto& element : container.output_signature) {
            if (std::find(registers.begin(), registers.end(),
                          element.register_num) == registers.end()) {
                registers.push_back(element.register_num);
            }
        }
        std::sort(registers.begin(), registers.end());
        bool viewport = false;
        const char* refusal = nullptr;
        bool through_index_list = false;
        if (registers == pso.capture->capture_registers) {
            pso.vertex_cull.vertex_msl = passthrough_for(
                container, 0, 0, /*dense=*/true, viewport, refusal,
                vertices, &through_index_list);
        }
        if (refusal != nullptr) {
            unimplemented(api, refusal);
            return E_NOTIMPL;
        }
        if (pso.vertex_cull.vertex_msl.empty() || !through_index_list) {
            unimplemented(api, "the cull distances of a vertex shader "
                               "whose outputs pass C cannot draw");
            return E_NOTIMPL;
        }
    } else if (per_vertex != 0 || vi_replay) {
        // GetAttributeAtVertex: the captured vertices are drawn
        // NON-indexed through the assembled primitives' record ids (D3D's
        // vertex order, an odd strip triangle n, n + 2, n + 1), each
        // vertex carrying its primitive's copies of the registers.
        const auto container = parse_kept(pso.vs->bytecode);
        bool viewport = false;
        bool through = false;
        const char* refusal = nullptr;
        pso.per_vertex_msl =
            passthrough_for(container, 0, 0, /*dense=*/true, viewport,
                            refusal, per_vertex_primitive, &through,
                            nullptr, per_vertex, /*force_index_list=*/true);
        pso.per_vertex_primitive = per_vertex_primitive;
        // The clipper counts over the captured records (count_clip).
        pso.lowered_clip.own()[0] = ::vitreo::graphics::stats_clip_layout_of(
            container.output_signature, pso.capture->capture_registers, 0);
        if (refusal != nullptr) {
            unimplemented(api, refusal);
            return E_NOTIMPL;
        }
        if (pso.per_vertex_msl.empty() || !through) {
            unimplemented(api, "GetAttributeAtVertex: the vertex shader's "
                               "outputs cannot be passed through");
            return E_NOTIMPL;
        }
    }
    return S_OK;
}

/// lower_shader_stages: the hull and domain shaders.
u32 lower_tessellation_stages(Frontend& frontend, const Frontend::PipelineSource& src,
                              PipelineState& pso, bool geometry,
                              const RasterPassRequest& raster_request,
                              const char* api) {
    std::vector<u8> hull_bytes;
    std::vector<u8> domain_bytes;
    if (u32 error = read_lowered_stage(frontend, src.hs, hull_bytes, api); error != S_OK) {
        return error;
    }
    if (u32 error = read_lowered_stage(frontend, src.ds, domain_bytes, api); error != S_OK) {
        return error;
    }
    ::vitreo::graphics::DxbcTranslationOptions hull_options{};
    hull_options.view_id = pso.view_id;
    {
        const auto container =
            ::vitreo::graphics::parse_dxbc(hull_bytes.data(), hull_bytes.size());
        guard_flat_stage(container, hull_options);
    }
    hull_options.emulate_tessellation = true;
    hull_options.domain_to_compute = true;
    hull_options.gs_input_record_registers = pso.capture->capture_registers;
    CompiledShader hull_shader;
    FlatCompiled lowered =
        compile_flat(std::move(hull_bytes), ::vitreo::graphics::ShaderStage::Hull,
                     hull_options, hull_shader, api, pso.root.get());
    pso.tessellation.hull = std::move(hull_shader);
    if (lowered.hr != S_OK) return fail_lower(lowered, api);
    if (!lowered.spirv.hs_lowered_to_compute) {
        unimplemented(api, "the hull shader translated without its "
                           "compute lowering");
        return E_NOTIMPL;
    }
    ::vitreo::graphics::DxbcTranslationOptions domain_options{};
    domain_options.view_id = pso.view_id;
    {
        const auto container =
            ::vitreo::graphics::parse_dxbc(domain_bytes.data(), domain_bytes.size());
        guard_flat_stage(container, domain_options);
    }
    domain_options.emulate_tessellation = true;
    domain_options.domain_to_compute = true;
    CompiledShader domain_shader;
    FlatCompiled domain_lowered = compile_flat(
        std::move(domain_bytes), ::vitreo::graphics::ShaderStage::Domain,
        domain_options, domain_shader, api, pso.root.get());
    pso.tessellation.domain_stage = std::move(domain_shader);
    if (domain_lowered.hr != S_OK) return fail_lower(domain_lowered, api);
    // A domain shader may output nothing (a geometry shader after it
    // then reads 0); its records are then empty.
    if (!domain_lowered.spirv.ds_lowered_to_compute) {
        unimplemented(api, "the domain shader translated without its "
                           "compute lowering");
        return E_NOTIMPL;
    }
    if (domain_lowered.spirv.tess_domain != lowered.spirv.tess_domain ||
        domain_lowered.spirv.hs_output_control_points !=
            lowered.spirv.hs_output_control_points) {
        return refuse(E_INVALIDARG,
                      "%s: the domain shader's domain %u / %u control points differ "
                      "from the hull shader's %u / %u",
                      api, domain_lowered.spirv.tess_domain,
                      domain_lowered.spirv.hs_output_control_points,
                      lowered.spirv.tess_domain, lowered.spirv.hs_output_control_points);
    }
    auto& program = pso.tessellation;
    program.active = true;
    program.tess_domain = lowered.spirv.tess_domain;
    program.partitioning = lowered.spirv.tess_partitioning;
    program.output_primitive = lowered.spirv.tess_output_primitive;
    program.input_control_points = lowered.spirv.hs_input_control_points;
    program.output_control_points = lowered.spirv.hs_output_control_points;
    program.max_tess_factor = lowered.spirv.hs_max_tess_factor;
    const auto patch_bound = ::vitreo::graphics::tess::tess_patch_bound(
        program.tess_domain, program.partitioning, program.output_primitive,
        program.max_tess_factor);
    program.patch_points = patch_bound.points;
    program.patch_indices = patch_bound.indices;
    program.cp_record_vec4s = std::max(lowered.spirv.hs_cp_record_vec4s, 1u);
    program.pc_record_vec4s = std::max(lowered.spirv.hs_pc_record_vec4s, 1u);
    program.domain_records = domain_lowered.spirv.capture_registers;
    {
        const auto container = parse_kept(program.domain_stage->bytecode);
        pso.lowered_clip.own()[0] = ::vitreo::graphics::stats_clip_layout_of(
            container.output_signature, program.domain_records, 0);
    }
    if (!geometry) {
        // Learn (CreateGeometryShaderWithStreamOutput): with no geometry
        // shader, stream output captures the prior stage. A domain
        // shader's outputs are those vertices. RasterizedStream 0 draws
        // them through the passthrough already built for this pipeline.
        // D3D12_SO_NO_RASTERIZED_STREAM and every other stream index
        // leave the rasterizer unbound, so the domain shader then has
        // no SV_Position requirement.
        const bool raster_stream0 =
            !pso.stream_output.active ||
            pso.stream_output.rasterized_stream == 0;
        if (raster_stream0) {
            const auto container = parse_kept(program.domain_stage->bytecode);
            bool viewport = false;
            const char* refusal = nullptr;
            // The raster pass C reads the domain records through the
            // tessellator's index list, as many triangles as it wrote.
            RasterPassRequest tess_raster = raster_request;
            tess_raster.source.gpu_primitive_limit = true;
            if (u32 error = lower_raster_shape(pso, program.output_primitive == 1u   ? 1u
                                         : program.output_primitive == 2u ? 2u
                                                                          : 3u,
                                         tess_raster, api);
                error != S_OK) {
                return error;
            }
            program.passthrough_msl = passthrough_for(
                container, 0, 0, /*dense=*/true, viewport, refusal,
                program.output_primitive == 1u   ? 1u
                : program.output_primitive == 2u ? 2u
                                                 : 3u,
                &program.passthrough_through_index_list,
                pso.raster.active ? &tess_raster : nullptr,
                pso.ps->per_vertex_inputs);
            if (refusal != nullptr) {
                unimplemented(api, refusal);
                return E_NOTIMPL;
            }
            if (program.passthrough_msl.empty()) {
                // As for a geometry shader: the stage feeding the
                // rasterizer must output SV_Position.
                d3d12_diag("%s: the rasterized domain shader has no "
                           "SV_Position -> E_INVALIDARG", api);
                return E_INVALIDARG;
            }
        }
        if (pso.stream_output.active) {
            pso.stream_output.registers = program.domain_records;
        }
    }
    return S_OK;
}

/// lower_shader_stages: the geometry shader.
u32 lower_geometry_stage(Frontend& frontend, const Frontend::PipelineSource& src,
                         PipelineState& pso, bool hull,
                         const RasterPassRequest& raster_request, const char* api) {
    std::vector<u8> bytes;
    if (u32 error = read_lowered_stage(frontend, src.gs, bytes, api); error != S_OK) return error;
    ::vitreo::graphics::DxbcTranslationOptions options{};
    options.view_id = pso.view_id;
    {
        const auto container =
            ::vitreo::graphics::parse_dxbc(bytes.data(), bytes.size());
        guard_flat_stage(container, options);
    }
    options.emulate_geometry_with_compute = true;
    options.gs_input_record_registers =
        hull ? pso.tessellation.domain_records : pso.capture->capture_registers;
    CompiledShader kernel;
    FlatCompiled lowered =
        compile_flat(std::move(bytes), ::vitreo::graphics::ShaderStage::Geometry,
                     options, kernel, api, pso.root.get());
    pso.geometry.kernel = std::move(kernel);
    if (lowered.hr != S_OK) return fail_lower(lowered, api);
    if (!lowered.spirv.gs_lowered_to_compute) {
        unimplemented(api, "the geometry shader translated without its "
                           "compute lowering");
        return E_NOTIMPL;
    }
    const u32 vertices = ::vitreo::graphics::gs_vertices_per_invocation(
        lowered.spirv.gs_output_topology,
        lowered.spirv.gs_max_output_vertices);
    if (vertices == 0) {
        unimplemented(api,
                      "maxvertexcount cannot complete one output primitive");
        return E_NOTIMPL;
    }
    const auto container = parse_kept(pso.geometry.kernel->bytecode);
    bool viewport = false;
    const char* refusal = nullptr;
    const bool no_raster =
        pso.stream_output.active &&
        pso.stream_output.rasterized_stream == D3D12_SO_NO_RASTERIZED_STREAM;
    const u32 raster_stream =
        pso.stream_output.active && !no_raster
            ? pso.stream_output.rasterized_stream
            : 0u;
    RasterPassRequest gs_raster = raster_request;
    gs_raster.source.vertices_per_invocation = vertices;
    if (u32 error = lower_raster_shape(pso, lowered.spirv.gs_output_topology == 1u   ? 1u
                                 : lowered.spirv.gs_output_topology == 3u ? 2u
                                                                          : 3u,
                                 gs_raster, api);
        error != S_OK) {
        return error;
    }
    std::string passthrough =
        passthrough_for(container, raster_stream, vertices, /*dense=*/false,
                        viewport, refusal,
                        lowered.spirv.gs_output_topology == 1u   ? 1u
                        : lowered.spirv.gs_output_topology == 3u ? 2u
                                                                 : 3u,
                        nullptr, pso.raster.active ? &gs_raster : nullptr,
                        pso.ps->per_vertex_inputs);
    if (refusal != nullptr) {
        unimplemented(api, refusal);
        return E_NOTIMPL;
    }
    const u32 stream_mask = lowered.spirv.gs_stream_mask == 0
                                ? 1u
                                : lowered.spirv.gs_stream_mask;
    // A stream that is rasterized needs an SV_Position. NO_RASTERIZED
    // does not. A multi-stream shader rasterizing a stream other than
    // 0 is E_INVALIDARG when that stream has outputs and no position.
    if (!no_raster && passthrough.empty() &&
        lowered.spirv.gs_output_registers != 0 &&
        (stream_mask & (1u << raster_stream)) != 0 &&
        (raster_stream != 0 || stream_mask == 1u)) {
        // The rasterizer reads SV_Position from the last stage before
        // it; D3D12 rejects a pipeline that rasterizes a stream without
        // one (E_INVALIDARG), which is not a gap of this emulation.
        d3d12_diag("%s: the rasterized geometry stream has no "
                   "SV_Position -> E_INVALIDARG", api);
        return E_INVALIDARG;
    }
    if (no_raster) passthrough.clear();
    const u32 prim = lowered.spirv.gs_input_primitive;
    const u32 type = pso.graphics.topology_type;
    if (hull) {
        const u32 produced = pso.tessellation.output_primitive == 1u   ? 1u
                             : pso.tessellation.output_primitive == 2u ? 2u
                                                                       : 3u;
        const bool ok = prim == produced;
        if (!ok) {
            return refuse(E_INVALIDARG,
                          "%s: the GS input primitive %u is not the tessellator's %u",
                          api, prim, produced);
        }
    } else if ((type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && prim != 1u) ||
               (type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE && prim != 2u &&
                prim != 4u) ||
               (type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE && prim != 3u &&
                prim != 6u) ||
               type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) {
        return refuse(E_INVALIDARG,
                      "%s: the GS input primitive %u does not match topology type %u",
                      api, prim, type);
    }
    if (pso.root &&
        !Frontend::root_covers(*pso.root, pso.geometry.kernel,
                     D3D12_SHADER_VISIBILITY_GEOMETRY)) {
        return refuse(E_INVALIDARG,
                      "%s: the root signature does not cover the GS's bindings", api);
    }
    auto& program = pso.geometry;
    program.active = true;
    program.passthrough_msl = std::move(passthrough);
    program.input_primitive = prim;
    program.output_topology = lowered.spirv.gs_output_topology;
    program.max_output_vertices = lowered.spirv.gs_max_output_vertices;
    program.instance_count = std::max(1u, lowered.spirv.gs_instance_count);
    program.stream_mask = stream_mask;
    program.output_record_vec4s = lowered.spirv.gs_output_registers;
    program.vertices_per_invocation = vertices;
    // PIPELINE_STATISTICS clips each stream's expanded records, which
    // hold the output registers in ascending order (gs_record_order).
    std::vector<u32> record_registers;
    for (const auto& element : container.output_signature) {
        if (std::find(record_registers.begin(), record_registers.end(),
                      element.register_num) == record_registers.end()) {
            record_registers.push_back(element.register_num);
        }
    }
    std::sort(record_registers.begin(), record_registers.end());
    for (u32 stream = 0; stream < 4; ++stream) {
        pso.lowered_clip.own()[stream] = ::vitreo::graphics::stats_clip_layout_of(
            container.output_signature, record_registers, stream);
    }
    (void)viewport;
    return S_OK;
}

}  // namespace

u32 Frontend::lower_shader_stages(const PipelineSource& src, PipelineState& pso,
                                  const char* api) {
    const bool hull = src.hs != 0 && shader_present(src.hs);
    const bool domain = src.ds != 0 && shader_present(src.ds);
    const bool geometry = src.gs != 0 && shader_present(src.gs);
    // Learn (D3D12_GRAPHICS_PIPELINE_STATE_DESC): the hull and domain shaders
    // are both set or both null.
    if (hull != domain) {
        return refuse(E_INVALIDARG, "%s: a %s shader without a %s shader", api,
                      hull ? "hull" : "domain", hull ? "domain" : "hull");
    }
    // Target-independent / conservative rasterization of the primitive that
    // reaches the rasterizer (@p vertices: 1 point, 2 line, 3 triangle):
    // what pass C draws for it (raster_primitive_for).
    RasterPassRequest raster_request{};
    raster_request.modes = raster_varyings(pso.ps);
    raster_request.source.barycentrics = pso.ps->raster_barycentrics;
    raster_request.source.edges_in_buffer = pso.raster.ps.edges_in_buffer;
    raster_request.edge_kernels = &pso.raster.edge_kernel_msl;
    if (!hull && !geometry) {
        return lower_vertex_stage_only(*this, pso, raster_request, api);
    }
    // A tessellated pipeline's primitive topology type is PATCH.
    if (hull &&
        pso.graphics.topology_type != D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH) {
        return refuse(E_INVALIDARG, "%s: hull and domain shaders with topology type %u, not PATCH",
                      api, pso.graphics.topology_type);
    }

    if (u32 error = capture_vertex_shader(pso, api); error != S_OK) return error;

    if (hull) {
        if (u32 error = lower_tessellation_stages(*this, src, pso, geometry,
                                                  raster_request, api);
            error != S_OK) {
            return error;
        }
    }

    if (geometry) {
        if (u32 error = lower_geometry_stage(*this, src, pso, hull, raster_request, api);
            error != S_OK) {
            return error;
        }
    }
    if (hull && pso.root &&
        (!root_covers(*pso.root, pso.tessellation.hull,
                      D3D12_SHADER_VISIBILITY_HULL) ||
         !root_covers(*pso.root, pso.tessellation.domain_stage,
                      D3D12_SHADER_VISIBILITY_DOMAIN))) {
        return refuse(E_INVALIDARG,
                      "%s: the root signature does not cover the HS's or DS's bindings", api);
    }
    return S_OK;
}

u32 Frontend::finish_graphics_pipeline(PipelineState& pso, const char* api) {
    GraphicsState& state = pso.graphics;
    // Measured (a05 "topology type PATCH without HS/DS"): PATCH with no
    // hull and domain shader is E_INVALIDARG. With both, the topology is
    // the one the tessellator consumes.
    if (state.topology_type == D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH &&
        !pso.tessellation.active) {
        return refuse(E_INVALIDARG, "%s: topology type PATCH without a hull and domain shader",
                      api);
    }
    // Measured (a05 pso): the strip-cut value is one of the three; no
    // format past NumRenderTargets; the depth / stencil functions and ops
    // are valid when the test is on; the sample quality is one the formats
    // have.
    if (state.strip_cut > D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF) {
        return refuse(E_INVALIDARG, "%s: IBStripCutValue %u", api, state.strip_cut);
    }
    for (u32 index = state.num_render_targets; index < 8; ++index) {
        if (state.rtv_formats[index] != DXGI_FORMAT_UNKNOWN) {
            return refuse(E_INVALIDARG,
                          "%s: RTVFormats[%u] %u is set at or past NumRenderTargets %u", api,
                          index, state.rtv_formats[index], state.num_render_targets);
        }
    }
    // A pixel shader may write SV_Target outputs past NumRenderTargets or
    // into a slot with no format (measured, a72 pso: SV_Target0 with
    // NumRenderTargets 0, with or without a DSV; SV_Target0..1 with 1;
    // SV_Target3 with 2; all S_OK). Those writes are discarded: the PS is
    // compiled without them (color_output_mask).
    const auto func_valid = [](u32 f) {
        return f >= D3D12_COMPARISON_FUNC_NEVER && f <= D3D12_COMPARISON_FUNC_ALWAYS;
    };
    const auto op_valid = [](u32 o) {
        return o >= D3D12_STENCIL_OP_KEEP && o <= D3D12_STENCIL_OP_DECR;
    };
    if (state.depth_enable &&
        (!func_valid(state.depth_func) ||
         state.depth_write_mask > D3D12_DEPTH_WRITE_MASK_ALL)) {
        return refuse(E_INVALIDARG, "%s: depth enabled with DepthFunc %u / DepthWriteMask %u",
                      api, state.depth_func, state.depth_write_mask);
    }
    if (state.stencil_enable) {
        for (const auto* face : {&state.front, &state.back}) {
            if (!func_valid(face->func) || !op_valid(face->fail) ||
                !op_valid(face->depth_fail) || !op_valid(face->pass)) {
                return refuse(E_INVALIDARG,
                              "%s: stencil enabled with %s face func %u ops %u/%u/%u", api,
                              face == &state.front ? "front" : "back", face->func,
                              face->fail, face->depth_fail, face->pass);
            }
        }
    }
    {
        u32 format = state.dsv_format;
        for (u32 index = 0; index < state.num_render_targets; ++index) {
            if (state.rtv_formats[index] != DXGI_FORMAT_UNKNOWN) {
                format = state.rtv_formats[index];
                break;
            }
        }
        if (format != DXGI_FORMAT_UNKNOWN) {
            const u32 levels = layout().quality_levels(format, state.sample_count);
            if (levels == 0 || (state.sample_quality >= levels &&
                                state.sample_quality != 0xFFFFFFFFu &&
                                state.sample_quality != 0xFFFFFFFEu)) {
                return refuse(E_INVALIDARG,
                              "%s: SampleDesc {%u, %u}: format %u has %u quality levels at "
                              "that count",
                              api, state.sample_count, state.sample_quality, format, levels);
            }
        }
    }
    // The input layout: every non-system-value input of the vertex shader
    // is fed (a missing one, or no layout at all, is E_INVALIDARG), the
    // root signature allows an input assembler layout when there is one, and
    // one input slot is either per-vertex or per-instance (measured, a05 pso
    // "input layout missing COLOR", "no input layout", "root signature
    // without ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT", "COLOR per-instance in the
    // per-vertex slot 0").
    if (!state.input_layout.empty() && pso.root &&
        (pso.root->flags &
         D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT) == 0) {
        return refuse(E_INVALIDARG,
                      "%s: an input layout with a root signature without "
                      "ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT",
                      api);
    }
    for (const auto& input : pso.vs->inputs) {
        if (input.system_value != 0) continue;
        const bool fed = std::any_of(
            state.input_layout.begin(), state.input_layout.end(),
            [&](const InputElement& e) {
                return e.semantic_index == input.semantic_index &&
                       semantic_equal(e.semantic, input.semantic);
            });
        if (!fed) {
            return refuse(E_INVALIDARG,
                          "%s: the input layout does not feed VS input %s%u", api,
                          input.semantic.c_str(), input.semantic_index);
        }
    }
    for (const InputElement& a : state.input_layout) {
        for (const InputElement& b : state.input_layout) {
            if (a.input_slot == b.input_slot && a.slot_class != b.slot_class) {
                return refuse(E_INVALIDARG,
                              "%s: input slot %u mixes per-vertex and per-instance elements",
                              api, a.input_slot);
            }
        }
    }
    // Learn (D3D12_BLEND_DESC::IndependentBlendEnable): FALSE uses only
    // RenderTarget[0]; RenderTarget[1..7] are ignored, and so not validated.
    // TRUE validates all eight, those at or past NumRenderTargets too
    // (measured, d3d12_a71_pso_unused_state_probe on WARP and an RTX 4080
    // SUPER: RT[1] SrcBlend 0 under NumRenderTargets 1 is S_OK without
    // independent blending, E_INVALIDARG with it; RT[3] SrcBlendAlpha
    // SRC_COLOR under NumRenderTargets 0 with it is E_INVALIDARG).
    const u32 blend_descs = state.independent_blend ? 8u : 1u;
    for (u32 index = 0; index < blend_descs; ++index) {
        const RenderTargetBlend& b = state.blend[index];
        // Learn (D3D12_RENDER_TARGET_BLEND_DESC): the alpha factors take no
        // colour factor (measured, a05 pso "SrcBlendAlpha SRC_COLOR").
        const auto colour_factor = [](u32 f) {
            return f == D3D12_BLEND_SRC_COLOR || f == D3D12_BLEND_INV_SRC_COLOR ||
                   f == D3D12_BLEND_DEST_COLOR || f == D3D12_BLEND_INV_DEST_COLOR ||
                   f == D3D12_BLEND_SRC1_COLOR || f == D3D12_BLEND_INV_SRC1_COLOR;
        };
        if (b.blend_enable &&
            (colour_factor(b.src_blend_alpha) || colour_factor(b.dest_blend_alpha))) {
            return refuse(E_INVALIDARG,
                          "%s: RenderTarget[%u] alpha blend factors %u/%u name a colour", api,
                          index, b.src_blend_alpha, b.dest_blend_alpha);
        }
        if (b.blend_enable &&
            (!blend_factor_valid(b.src_blend) ||
             !blend_factor_valid(b.dest_blend) ||
             !blend_factor_valid(b.src_blend_alpha) ||
             !blend_factor_valid(b.dest_blend_alpha) ||
             b.blend_op < D3D12_BLEND_OP_ADD || b.blend_op > D3D12_BLEND_OP_MAX ||
             b.blend_op_alpha < D3D12_BLEND_OP_ADD ||
             b.blend_op_alpha > D3D12_BLEND_OP_MAX)) {
            return refuse(E_INVALIDARG,
                          "%s: RenderTarget[%u] blend factors %u/%u/%u/%u ops %u/%u", api,
                          index, b.src_blend, b.dest_blend, b.src_blend_alpha,
                          b.dest_blend_alpha, b.blend_op, b.blend_op_alpha);
        }
    }
    for (u32 index = 0; index < 8; ++index) {
        const u32 format = state.rtv_formats[index];
        if (index >= state.num_render_targets) continue;
        if (format != DXGI_FORMAT_UNKNOWN &&
            ::vitreo::graphics::pixel_format_from_dxgi(format) ==
                ::vitreo::graphics::PixelFormat::Unknown) {
            // Windows takes any format here, BC1 and TYPELESS included
            // (measured, a05 pso).
            char why[96];
            std::snprintf(why, sizeof(why), "RTVFormats[%u] DXGI format %u has no Metal format",
                          index, format);
            unimplemented(api, why);
            return E_INVALIDARG;
        }
    }
    if (state.dsv_format != DXGI_FORMAT_UNKNOWN &&
        texture_format_for(state.dsv_format,
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ==
            ::vitreo::graphics::PixelFormat::Unknown) {
        // Windows takes a colour DSVFormat too (measured, a05 pso).
        char why[96];
        std::snprintf(why, sizeof(why), "DSVFormat DXGI format %u has no Metal format",
                      state.dsv_format);
        unimplemented(api, why);
        return E_INVALIDARG;
    }
    // UAV-only rendering at SampleDesc.Count N rasterizes through the
    // emulation's one-sample pass (raster_emulation_for): no Metal sample
    // count is involved. Count 0 (accepted only with no output) is one
    // sample.
    const bool uav_only = no_color_formats(state) &&
                          state.dsv_format == DXGI_FORMAT_UNKNOWN;
    if (!(uav_only && pso.raster.active) &&
        !m_backend.supports_texture_sample_count(std::max(1u, state.sample_count))) {
        return refuse(E_INVALIDARG, "%s: SampleDesc.Count %u is not a supported sample count",
                      api, state.sample_count);
    }
    // Map each input slot onto a backend vertex stream, and resolve
    // APPEND_ALIGNED_ELEMENT offsets. A slot whose own stream has a Metal
    // buffer index keeps that stream. A higher slot takes the lowest
    // bindable stream this layout has not claimed. A layout that needs
    // another stream fails: the slot is not dropped and it is not fetched
    // from a colliding index.
    static_assert(::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS ==
                  D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT);
    state.slot_stream.fill(0xFF);
    state.stream_slot.fill(0xFF);
    std::array<bool, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> claimed{};
    d3d11::VertexLayoutPackingState packing{};
    // B5G6R5, B5G5R5A1, B4G4R4A4 and B8G8R8X8 have IA_VERTEX_BUFFER on
    // Windows (d3d12_a41_format_sweep) and no Metal vertex format: a layout
    // that reads one is fetched by the vertex shader (vertex pulling).
    bool pull_only_format = false;
    std::vector<InputElement> resolved_layout = state.input_layout;
    for (InputElement& element : resolved_layout) {
        const u32 pulled_bytes =
            d3d11::pulled_only_vertex_format_bytes(element.format);
        if (element.input_slot >= D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
            (d3d11::vertex_format_info(element.format) == nullptr &&
             pulled_bytes == 0) ||
            element.slot_class > D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) {
            return refuse(E_INVALIDARG,
                          "%s: input element %s%u: InputSlot %u, Format %u (no vertex "
                          "format) or InputSlotClass %u",
                          api, element.semantic.c_str(), element.semantic_index,
                          element.input_slot, element.format, element.slot_class);
        }
        if (pulled_bytes != 0) pull_only_format = true;
        u32 resolved = 0;
        if (!d3d11::resolve_vertex_element_offset(
                element.input_slot, element.aligned_offset,
                pulled_bytes != 0
                    ? pulled_bytes
                    : d3d11::vertex_format_stride_from_dxgi(element.format),
                packing, resolved)) {
            return refuse(E_INVALIDARG,
                          "%s: input element %s%u: AlignedByteOffset 0x%x does not resolve "
                          "in slot %u",
                          api, element.semantic.c_str(), element.semantic_index,
                          element.aligned_offset, element.input_slot);
        }
        element.aligned_offset = resolved;
        const u32 slot = element.input_slot;
        if (state.slot_stream[slot] != 0xFF) continue;
        if (!::vitreo::graphics::vertex_stream_bindable(slot)) continue;
        state.slot_stream[slot] = static_cast<u8>(slot);
        state.stream_slot[slot] = static_cast<u8>(slot);
        claimed[slot] = true;
        state.stream_count = std::max(state.stream_count, slot + 1);
    }
    state.input_layout.share(std::move(resolved_layout));
    for (const InputElement& element : state.input_layout) {
        const u32 slot = element.input_slot;
        if (state.slot_stream[slot] != 0xFF) continue;
        bool placed = false;
        for (u32 stream = 0; stream < ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS;
             ++stream) {
            if (!::vitreo::graphics::vertex_stream_bindable(stream)) break;
            if (claimed[stream]) continue;
            state.slot_stream[slot] = static_cast<u8>(stream);
            state.stream_slot[stream] = static_cast<u8>(slot);
            claimed[stream] = true;
            state.stream_count = std::max(state.stream_count, stream + 1);
            placed = true;
            break;
        }
        if (!placed) {
            // D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT is 32; Metal's
            // vertex-stage buffer table leaves BACKEND_BINDABLE_VERTEX_STREAMS
            // (9) above the binding windows. The vertex shader then fetches
            // every input itself (vertex pulling): stream s is slot s.
            state.vertex_pulling = true;
            break;
        }
    }
    if (pull_only_format) state.vertex_pulling = true;
    if (state.vertex_pulling) {
        for (u32 slot = 0; slot < D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
             ++slot) {
            state.slot_stream[slot] = static_cast<u8>(slot);
            state.stream_slot[slot] = static_cast<u8>(slot);
        }
        state.stream_count = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
        return S_OK;
    }
    for (u32 stream = 0; stream < state.stream_count; ++stream) {
        if (!claimed[stream]) {
            state.stream_slot[stream] = static_cast<u8>(stream);
        }
    }
    if (pso.mesh.active) return finish_mesh_pipeline(pso, api);
    return S_OK;
}

namespace {

/// The vertex-pull form of one input element feeding v#@p reg
/// (DxbcTranslationOptions::vertex_pull).
bool vertex_pull_element_for(const InputElement& element, u32 reg,
                             ::vitreo::graphics::DxbcTranslationOptions& options) {
    if (reg >= options.vertex_pull.size()) return false;
    ::vitreo::graphics::VertexPullElement pulled{};
    if (!d3d11::vertex_pull_format(element.format, pulled)) return false;
    pulled.slot = static_cast<u8>(element.input_slot);
    pulled.offset = element.aligned_offset;
    pulled.per_instance =
        element.slot_class == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
    pulled.step_rate = pulled.per_instance ? element.step_rate : 0u;
    options.vertex_pulling = true;
    options.vertex_pull[reg] = pulled;
    return true;
}

}  // namespace
u32 Frontend::finish_mesh_pipeline(PipelineState& pso, const char* api) {
    if (pso.mesh.ms_layout->raster_capture) {
        // Pass C over the captured records: each uint4 of the record is a
        // register of a synthetic output signature (mesh_stage.hpp
        // CaptureRecord), in the same order.
        std::vector<::vitreo::graphics::GsPassthroughOutput> outputs;
        for (const auto& record : pso.mesh.ms_layout->capture) {
            ::vitreo::graphics::GsPassthroughOutput output{};
            output.register_num = record.register_num;
            output.component_type = record.position ? 3u : record.component_type;
            output.is_position = record.position;
            output.component_system_values = record.system_values;
            outputs.push_back(output);
        }
        ::vitreo::graphics::RasterEmulationSource source{};
        source.gpu_primitive_limit = true;
        source.consecutive_records = true;
        pso.raster.vertex_msl = ::vitreo::graphics::generate_raster_emulation_vertex_msl(
            outputs, source, raster_varyings(pso.ps));
        if (pso.raster.vertex_msl.empty()) {
            unimplemented(api, "the mesh shader's outputs cannot be drawn by "
                               "the raster emulation");
            return E_INVALIDARG;
        }
    }
    ::vitreo::graphics::last_pipeline_failure().clear();
    auto pipeline = make_mesh_pipeline(pso, pso.mesh.ms->msl, pso.mesh.as->msl,
                                       pso.ps->present ? pso.ps->msl.str() : std::string(),
                                       pso.serial);
    if (!pipeline) {
        const std::string& why = ::vitreo::graphics::last_pipeline_failure();
        unimplemented(api, ("a mesh pipeline Metal refuses: " +
                            (why.empty() ? std::string("no backend reason") : why))
                               .c_str());
        return E_INVALIDARG;
    }
    pso.mesh.pipeline = std::move(pipeline);
    return S_OK;
}

std::unique_ptr<::vitreo::graphics::BackendPipeline> Frontend::make_mesh_pipeline(
    const PipelineState& pso, const std::string& ms_msl, const std::string& as_msl,
    const std::string& fragment_msl, u64 cache_key, int object, u32 payload_bytes) {
    ::vitreo::graphics::BackendMeshPipelineDesc desc{};
    ::vitreo::graphics::BackendPipelineDesc& render = desc.render;
    render.vertex_shader_msl = ms_msl;
    render.vertex_math_mode = pso.mesh.ms->math_mode;
    render.fragment_shader_msl = fragment_msl;
    render.fragment_math_mode = pso.ps->math_mode;
    render.vertex_entry_point = ::vitreo::graphics::kMeshStageEntryPoint;
    render.fragment_entry_point = "main0";
    apply_color_state(pso.graphics, pso.ps->present, render);
    if (pso.mesh.ms_layout->raster_capture) {
        // The capture draws nothing: no fragment function, and it runs in
        // a pass of its own on the 1x1 capture target (capture_target).
        ::vitreo::graphics::BackendPipelineDesc plain{};
        plain.vertex_shader_msl = std::move(render.vertex_shader_msl);
        plain.vertex_math_mode = render.vertex_math_mode;
        plain.vertex_entry_point = render.vertex_entry_point;
        plain.color_formats[0] = ::vitreo::graphics::PixelFormat::RGBA8Unorm;
        plain.color_format = plain.color_formats[0];
        plain.sample_count = 1;
        render = std::move(plain);
    }
    render.cache_key = cache_key;
    desc.mesh_entry_point = ::vitreo::graphics::kMeshStageEntryPoint;
    desc.threads_per_mesh_threadgroup = pso.mesh.ms_layout->thread_count();
    if (object < 0 ? pso.mesh.as->present : object != 0) {
        desc.object_entry_point = ::vitreo::graphics::kMeshStageEntryPoint;
        desc.object_shader_msl = as_msl;
        desc.object_math_mode = pso.mesh.as->math_mode;
        desc.threads_per_object_threadgroup = pso.mesh.as_layout->thread_count();
        desc.payload_bytes = payload_bytes != 0
                                 ? payload_bytes
                                 : std::max(pso.mesh.as_layout->state.payload_words, 1u) * 4u;
    } else {
        desc.object_entry_point.clear();
    }
    auto pipeline = m_backend.create_mesh_pipeline(desc);
    if (!pipeline || !pipeline->valid()) return nullptr;
    return pipeline;
}

PipelineState* Frontend::general_vertex_pipeline(PipelineState& pso) {
    if (pso.general_program) return &pso;
    if (PipelineState* made = pso.ready_general_vertex.load(std::memory_order_acquire)) return made;
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    if (!pso.general_vertex) {
        auto general = std::make_unique<PipelineState>();
        general->general_program = true;
        // A serial and a digest of its own: caches keyed by them must tell its
        // programs from those of pso.
        general->serial = pso.serial ^ (u64{1} << 62);
        general->cache_digest = general_vertex_digest(pso);
        general->address = pso.address;
        general->root = pso.root;
        general->graphics = pso.graphics;
        general->flags = pso.flags;
        general->node_mask = pso.node_mask;
        general->view_id = pso.view_id;
        general->ps = pso.ps;
        general->vertex_cull.active = pso.vertex_cull.active;
        general->vertex_cull.instance_invariant.store(
            pso.vertex_cull.instance_invariant.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        const u32 saved_view = build_scratch().view_id;
        build_scratch().view_id = pso.view_id;
        const u32 error = shared_shader(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex,
                                        general->vs, "ExecuteCommandLists", pso.root,
                                        D3D12_SHADER_VISIBILITY_VERTEX, nullptr, true);
        build_scratch().view_id = saved_view;
        if (error != S_OK) return nullptr;
        pso.general_vertex = std::move(general);
        pso.ready_general_vertex.store(pso.general_vertex.get(), std::memory_order_release);
    }
    return pso.general_vertex.get();
}

::vitreo::graphics::BackendPipeline* Frontend::pipeline_variant(
    PipelineState& pso,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    bool statistics) {
    ensure_backend_built(pso);
    // The draw's strides can come with the binding (dynamic_variant). Metal
    // takes multiples of 4 there; at 0 every vertex and instance reads the
    // element at the offset, which is what D3D's stride 0 means.
    const auto fits_dynamic = [&] {
        for (u32 stream = 0; stream < strides.size(); ++stream) {
            if ((pso.dynamic_stream_mask & (1u << stream)) != 0 && (strides[stream] & 3u) != 0) {
                return false;
            }
        }
        return true;
    };
    u64 key = 1469598103934665603ull;
    for (u32 stride : strides) key = (key ^ stride) * 1099511628211ull;
    // What was made before is read without the lock, which another thread
    // holds while it compiles.
    if (!statistics) {
        if (auto* const ready = pso.ready_dynamic.load(std::memory_order_acquire);
            ready != nullptr && fits_dynamic()) {
            return ready;
        }
    }
    for (const auto* ready = pso.ready_variants.load(std::memory_order_acquire); ready != nullptr;
         ready = ready->next) {
        if (ready->key == key && ready->statistics == statistics) return ready->pipeline;
    }
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    if (!statistics && !pso.dynamic_variant && pso.dynamic_warm) {
        const DrawCompile compiles(*this, pso);
        pso.dynamic_variant = make_render_variant(pso, {}, false, true);
        pso.dynamic_warm = static_cast<bool>(pso.dynamic_variant);
        pso.ready_dynamic.store(pso.dynamic_variant.get(), std::memory_order_release);
    }
    if (!statistics && pso.dynamic_variant && fits_dynamic()) return pso.dynamic_variant.get();
    auto& variants = statistics ? pso.statistics_variants : pso.variants;
    if (auto found = variants.find(key); found != variants.end()) {
        return found->second.get();
    }
    ::vitreo::graphics::frame_profile::Scope profile_compile(
        ::vitreo::graphics::frame_profile::Time::VariantCompile);
    if (::vitreo::graphics::frame_profile::enabled()) {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::VariantCompiles);
    }
    // A refusal is remembered too: the draws that need it are skipped, not
    // translated again one by one.
    const BuildPool::FrameWaits waits(m_build_pool);
    const auto start = std::chrono::steady_clock::now();
    auto pipeline = make_render_variant(pso, strides, statistics, false);
    std::string where = "a first draw's strides";
    for (u32 stream = 0; stream < strides.size(); ++stream) {
        if ((pso.dynamic_stream_mask & (1u << stream)) == 0) continue;
        where += (where.back() == 's' ? " " : "/") + std::to_string(strides[stream]);
    }
    // Why no build made it ahead of the draw.
    where += statistics                       ? " (counted by a statistics query)"
             : pso.graphics.vertex_pulling    ? " (refused for a shader that fetches its vertices)"
             : pso.vertex_cull.active         ? " (cull distances)"
             : !pso.per_vertex_msl.empty()    ? " (per-vertex inputs)"
             : pso.general_program            ? " (the general program)"
             : pso.dynamic_variant != nullptr ? " (no multiple of 4)"
                                              : " (no variant with strides from the draw)";
    note_build_stall(where.c_str(), 1, start, pso.deferred ? pso.deferred->created : start);
    ::vitreo::graphics::BackendPipeline* raw = pipeline.get();
    variants.emplace(key, std::move(pipeline));
    pso.ready_storage.push_back(
        {key, statistics, raw, pso.ready_variants.load(std::memory_order_relaxed)});
    pso.ready_variants.store(&pso.ready_storage.back(), std::memory_order_release);
    return raw;
}

namespace {

/// The published variant @p key (its pipeline null: refused), or null. Read
/// without the pipeline's variant lock, which another thread holds while it
/// compiles.
[[nodiscard]] const PipelineState::ReadyVariant* ready_cull_variant(const PipelineState& pso,
                                                                    u64 key) {
    const auto* ready = pso.vertex_cull.ready.load(std::memory_order_acquire);
    while (ready != nullptr && ready->key != key) ready = ready->next;
    return ready;
}

/// Publish @p pipeline (null: refused) as variant @p key, which a draw asked
/// for, and return it. The caller holds the pipeline's variant lock.
::vitreo::graphics::BackendPipeline* publish_cull_variant(
    Frontend& frontend, PipelineState& pso, u64 key,
    ::vitreo::graphics::BackendPipeline* pipeline) {
    if (ready_cull_variant(pso, key) == nullptr) {
        if (pipeline != nullptr) {
            frontend.m_drawn_pipelines->note(DrawnPipelineList::variant(pso.cache_digest, key));
            if (pso.vertex_cull.instance_invariant.load(std::memory_order_relaxed)) {
                if (key == kReadyNativeInstanceCull) ++frontend.m_native_culls_drawn;
                if (key <= 3) ++frontend.m_corner_culls_drawn;
            }
        }
        auto& ready = pso.vertex_cull.ready;
        pso.ready_storage.push_back(
            {key, false, pipeline, ready.load(std::memory_order_relaxed)});
        ready.store(&pso.ready_storage.back(), std::memory_order_release);
    }
    return pipeline;
}

}  // namespace

::vitreo::graphics::BackendPipeline* Frontend::cull_decode_variant(PipelineState& pso) {
    ensure_backend_built(pso);
    if (const auto* ready = ready_cull_variant(pso, kReadyCullDecode)) return ready->pipeline;
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    auto& cull = pso.vertex_cull;
    if (!cull.decode_pipeline && !cull.decode_refused.load(std::memory_order_relaxed)) {
        const DrawCompile compiles(*this, pso);
        cull.decode_pipeline = make_render_variant(pso, {}, false, false, 3u, false, true);
        if (!cull.decode_pipeline) cull.decode_refused.store(true, std::memory_order_relaxed);
    }
    return publish_cull_variant(*this, pso, kReadyCullDecode, cull.decode_pipeline.get());
}

::vitreo::graphics::BackendPipeline* Frontend::cull_index_variant(PipelineState& pso) {
    ensure_backend_built(pso);
    if (const auto* ready = ready_cull_variant(pso, kReadyCullIndex)) return ready->pipeline;
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    auto& cull = pso.vertex_cull;
    if (!cull.index_pipeline && !cull.index_refused.load(std::memory_order_relaxed)) {
        const DrawCompile compiles(*this, pso);
        // The shader pulls its inputs at the strides in the pull table: one
        // pipeline serves every stride.
        cull.index_pipeline = make_render_variant(pso, {}, false, false, 3u, true);
        if (!cull.index_pipeline) cull.index_refused.store(true, std::memory_order_relaxed);
    }
    return publish_cull_variant(*this, pso, kReadyCullIndex, cull.index_pipeline.get());
}

::vitreo::graphics::BackendPipeline* Frontend::corner_variant(
    PipelineState& pso, u32 corner_vertices, bool share_peers, bool pad_peers) {
    ensure_backend_built(pso);
    if (pso.vertex_cull.corner_refused) return nullptr;
    // The shader pulls its inputs at the strides in the pull table: one
    // pipeline serves every stride.
    const u64 key = corner_vertices | (share_peers ? (u64{1} << 32) : 0u) |
                    (pad_peers ? (u64{1} << 33) : 0u);
    if (const auto* ready = ready_cull_variant(pso, key)) return ready->pipeline;
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    if (pso.vertex_cull.corner_refused) return nullptr;
    auto& variants = pso.vertex_cull.corner_variants;
    if (auto found = variants.find(key); found != variants.end()) {
        // The background build made it: further draws take it without the lock.
        return publish_cull_variant(*this, pso, key, found->second.get());
    }
    ::vitreo::graphics::frame_profile::Scope profile_compile(
        ::vitreo::graphics::frame_profile::Time::VariantCompile);
    if (::vitreo::graphics::frame_profile::enabled()) {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::VariantCompiles);
    }
    std::unique_ptr<::vitreo::graphics::BackendPipeline> pipeline;
    // Padding shifts Metal's primitive IDs. PSOs that observe them must
    // keep the original triangle stream.
    if (share_peers && pad_peers && pso.ps->reads_primitive_id) {
        variants.emplace(key, nullptr);
        return publish_cull_variant(*this, pso, key, nullptr);
    }
    {
        const DrawCompile compiles(*this, pso);
        pipeline = make_render_variant(pso, {}, false, false, corner_vertices,
                                       false, false, false, share_peers, pad_peers);
    }
    if (pipeline && share_peers && !pad_peers &&
        !pso.vertex_cull.instance_invariant.load(std::memory_order_relaxed)) {
        pso.vertex_cull.peer_cull_active.store(true, std::memory_order_relaxed);
    }
    if (!pipeline && !share_peers) {
        pso.vertex_cull.corner_refused = true;
        return nullptr;
    }
    ::vitreo::graphics::BackendPipeline* raw = pipeline.get();
    variants.emplace(key, std::move(pipeline));
    return publish_cull_variant(*this, pso, key, raw);
}

::vitreo::graphics::BackendPipeline* Frontend::native_instance_cull_variant(PipelineState& pso) {
    ensure_backend_built(pso);
    if (const auto* ready = ready_cull_variant(pso, kReadyNativeInstanceCull)) {
        return ready->pipeline;
    }
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    auto& cull = pso.vertex_cull;
    if (!cull.native_instance_refused && !cull.native_instance_pipeline) {
        const DrawCompile compiles(*this, pso);
        cull.native_instance_pipeline = make_render_variant(pso, {}, false, false, 0u,
                                                             false, false, true);
        cull.native_instance_refused = !cull.native_instance_pipeline;
    }
    return publish_cull_variant(*this, pso, kReadyNativeInstanceCull,
                                cull.native_instance_pipeline.get());
}

std::pair<::vitreo::graphics::BackendPipeline*, ::vitreo::graphics::BackendPipeline*>
Frontend::instance_cull_variants(PipelineState& pso, bool indirect) {
    ensure_backend_built(pso);
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    auto& cull = pso.vertex_cull;
    auto& refused = indirect ? cull.instance_indirect_refused : cull.instance_prepass_refused;
    auto& producer_pipeline = indirect ? cull.instance_args_pipeline : cull.instance_prepass_pipeline;
    auto& consumer_pipeline = indirect ? cull.instance_survivor_pipeline : cull.instance_flags_pipeline;
    if (refused) return {};
    if (!producer_pipeline) {
        if (indirect && pso.ps->present) {
            const auto fragment = parse_kept(pso.ps->bytecode);
            if (!fragment.has_input_signature || pso.ps->reads_primitive_id ||
                std::any_of(fragment.input_signature.begin(), fragment.input_signature.end(),
                    [](const auto& input) {
                        return input.system_value_type == D3D_NAME_CULL_DISTANCE;
                    })) {
                refused = true;
                return {};
            }
        }
        auto producer = make_render_variant(pso, {}, false, false, 3u,
            false, false, false, false, false,
            indirect ? InstanceCullPass::ProduceArgs : InstanceCullPass::Produce);
        auto consumer = producer ? make_render_variant(pso, {}, false, false, indirect ? 0u : 3u,
            false, false, indirect, false, false,
            indirect ? InstanceCullPass::ConsumeArgs : InstanceCullPass::Consume) : nullptr;
        if (!producer || !consumer) {
            refused = true;
            return {};
        }
        producer_pipeline = std::move(producer);
        consumer_pipeline = std::move(consumer);
    }
    return {producer_pipeline.get(), consumer_pipeline.get()};
}

std::unique_ptr<::vitreo::graphics::BackendPipeline> Frontend::make_render_variant(
    PipelineState& pso,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    bool statistics, bool dynamic, u32 corner_vertices, bool cull_index, bool cull_decode,
    bool native_instance_cull, bool share_cull_peers, bool pad_cull_peers,
    InstanceCullPass instance_cull) {
    const bool produce_args = instance_cull == InstanceCullPass::ProduceArgs;
    const bool consume_args = instance_cull == InstanceCullPass::ConsumeArgs;
    const bool instance_producer = instance_cull == InstanceCullPass::Produce || produce_args;
    const bool instance_consumer = instance_cull == InstanceCullPass::Consume;
    if ((cull_index || cull_decode) && corner_vertices != 3) return nullptr;
    const bool prove_instance_cull = corner_vertices == 3 && !cull_index && !cull_decode &&
                                    switches::d3d12::use_native_instance_cull();
    const bool cull_shader = corner_vertices != 0 || native_instance_cull;
    u64 key = 1469598103934665603ull;
    for (u32 stride : strides) key = (key ^ stride) * 1099511628211ull;
    const GraphicsState& state = pso.graphics;
    // The translations below run at replay: with this pipeline's SV_ViewID
    // (compile_shader reads build_scratch().view_id).
    struct ViewIdScope {
        u32& slot;
        u32 saved;
        ~ViewIdScope() { slot = saved; }
    } view_scope{build_scratch().view_id, build_scratch().view_id};
    build_scratch().view_id = pso.view_id;
    ::vitreo::graphics::BackendPipelineDesc desc{};
    // The vertex attributes: each input element matched to the vertex
    // shader's input register by semantic (D3D12_INPUT_ELEMENT_DESC), and
    // the translated shader specialised to the element's storage type.
    ::vitreo::graphics::DxbcTranslationOptions vs_options{};
    vs_options.view_id = pso.view_id;
    vs_options.guard_buffer_bounds = true;
    vs_options.uavs_in_every_stage = true;  // D3D12: UAVs in all stages
    vs_options.vertex_cull_distances_culled_by_caller = true;
    bool specialize = false;
    std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> inferred{};
    for (const InputElement& element : state.input_layout) {
        const CompiledShader::Input* input = nullptr;
        for (const auto& candidate : pso.vs->inputs) {
            if (candidate.semantic_index == element.semantic_index &&
                semantic_equal(candidate.semantic, element.semantic)) {
                input = &candidate;
                break;
            }
        }
        // An element the shader does not read is fetched by nothing.
        if (input == nullptr) continue;
        if (state.vertex_pulling || cull_shader) {
            // The shader fetches it itself (vertex_pull_element_for).
            if (!vertex_pull_element_for(element, input->register_num,
                                         vs_options)) {
                if (corner_vertices != 0) {
                    static std::atomic<u32> logged{0};
                    if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::fprintf(stderr,
                                     "[d3d12] cull-in-draw variant refused (capture "
                                     "path kept): input %s%u format %u cannot be "
                                     "pulled\n",
                                     element.semantic.c_str(), element.semantic_index,
                                     element.format);
                    }
                }
                return nullptr;
            }
            specialize = true;
            continue;
        }
        ::vitreo::graphics::BackendVertexAttribute attribute{};
        attribute.shader_location = input->register_num;
        attribute.offset = element.aligned_offset;
        attribute.buffer_index = state.slot_stream[element.input_slot];
        attribute.format = d3d11::vertex_format_from_dxgi(element.format);
        attribute.storage_component_type =
            d3d11::vertex_storage_component_type(element.format);
        attribute.shader_component_type =
            input->component_type == 1u
                ? ::vitreo::graphics::BackendVertexComponentType::UInt
                : input->component_type == 2u
                      ? ::vitreo::graphics::BackendVertexComponentType::SInt
                      : ::vitreo::graphics::BackendVertexComponentType::Float;
        if (attribute.format == ::vitreo::graphics::BackendVertexFormat::UInt1010102 &&
            attribute.shader_location < 32) {
            vs_options.vertex_input_unpack_uint1010102 |=
                1u << attribute.shader_location;
            specialize = true;
        } else if (attribute.storage_component_type !=
                       attribute.shader_component_type &&
                   attribute.shader_location <
                       vs_options.vertex_input_component_types.size()) {
            specialize = true;
            vs_options.vertex_input_component_types[attribute.shader_location] =
                attribute.storage_component_type ==
                        ::vitreo::graphics::BackendVertexComponentType::UInt
                    ? 1u
                    : attribute.storage_component_type ==
                              ::vitreo::graphics::BackendVertexComponentType::SInt
                          ? 2u
                          : 3u;
        }
        const unsigned stream = attribute.buffer_index;
        if (element.slot_class ==
            D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) {
            desc.vertex_buffer_per_instance[stream] = true;
            desc.vertex_buffer_step_rates[stream] = element.step_rate;
        }
        inferred[stream] = std::max(
            inferred[stream],
            attribute.offset + d3d11::vertex_format_stride(attribute.format));
        desc.vertex_attributes.push_back(attribute);
    }
    for (unsigned stream = 0; stream < strides.size() && !dynamic; ++stream) {
        desc.vertex_buffer_strides[stream] = strides[stream];
        // A stream the layout reads with stride 0 is a constant stream
        // (every vertex and instance reads the element at the offset, as the
        // D3D11 frontend measured for IASetVertexBuffers).
        if (strides[stream] == 0 && inferred[stream] != 0) {
            desc.vertex_buffer_constant[stream] = true;
            desc.vertex_buffer_strides[stream] = inferred[stream];
        }
    }
    if (dynamic) {
        if (statistics) return nullptr;
        // A shader that fetches its vertices takes them from the draw's table.
        desc.dynamic_vertex_strides = !state.vertex_pulling;
    }
    if (cull_shader) {
        // The shader fetches its list, its indexes and its inputs itself,
        // translated as the pipeline's own vertex shader is (root
        // signature, descriptor tables) plus the per-corner entry.
        if (statistics || dynamic) return nullptr;
        SharedText& cached = produce_args ? pso.vertex_cull.instance_args_msl
                             : consume_args ? pso.vertex_cull.instance_survivor_msl
                             : instance_producer ? pso.vertex_cull.instance_prepass_msl
                             : instance_consumer ? pso.vertex_cull.instance_flags_msl
                             : pad_cull_peers ? pso.vertex_cull.padded_peer_cull_msl
                             : share_cull_peers ? pso.vertex_cull.peer_cull_msl
                             : native_instance_cull ? pso.vertex_cull.native_instance_msl
                             : cull_index  ? pso.vertex_cull.index_msl
                             : cull_decode ? pso.vertex_cull.decode_msl
                                           : pso.vertex_cull.corner_msl;
        const bool corner_draw = !native_instance_cull && !cull_index && !cull_decode &&
                                 !instance_producer;
        desc.per_corner_cull = corner_draw;
        if (cached.empty() ||
            (corner_draw && !share_cull_peers && !instance_consumer &&
             pso.vertex_cull.corner_msl_vertices != corner_vertices)) {
            ShaderVariantOptions vertex{};
            vertex.vertex_pulling = true;
            vertex.vertex_pull = vs_options.vertex_pull;
            vertex.vertex_cull_corner_vertices = corner_vertices;
            vertex.vertex_cull_prove_instance = prove_instance_cull;
            vertex.vertex_cull_share_peers = share_cull_peers;
            vertex.vertex_cull_pad_peers = pad_cull_peers;
            vertex.vertex_cull_own_position = native_instance_cull && !consume_args;
            vertex.vertex_cull_instance_prepass = instance_producer;
            vertex.vertex_cull_instance_args = produce_args;
            vertex.vertex_cull_original_start = produce_args || consume_args;
            vertex.vertex_cull_private_distances = consume_args;
            vertex.vertex_cull_instance_flags = instance_consumer;
            if (instance_consumer) {
                const auto fragment = parse_kept(pso.ps->bytecode);
                vertex.vertex_cull_private_distances = !pso.ps->present ||
                    (fragment.has_input_signature &&
                     std::none_of(fragment.input_signature.begin(), fragment.input_signature.end(),
                         [](const auto& input) {
                             return input.system_value_type == D3D_NAME_CULL_DISTANCE;
                         }));
            }
            bool instance_invariant = false;
            bool peers_emitted = false;
            if (prove_instance_cull) {
                vertex.vertex_cull_instance_invariant = &instance_invariant;
            }
            if (share_cull_peers) vertex.vertex_cull_peers_emitted = &peers_emitted;
            vertex.vertex_cull_index_pass = cull_index;
            vertex.vertex_cull_decode_draw = cull_decode;
            const bool direct = native_instance_cull && !consume_args && !pso.general_program;
            vertex.vertex_direct = direct;
            CompiledShader built;
            if (compile_shader(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex,
                               built, "ExecuteCommandLists", pso.root.get(),
                               D3D12_SHADER_VISIBILITY_VERTEX, nullptr,
                               &vertex) != S_OK ||
                built.msl.empty()) {
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    std::fputs(native_instance_cull
                        ? "[d3d12] native instance cull variant did not translate; "
                          "using per-corner culling\n"
                        : "[d3d12] cull-in-draw variant refused (capture path kept): "
                          "the per-corner vertex shader did not translate\n", stderr);
                }
                return nullptr;
            }
            if (share_cull_peers && !peers_emitted &&
                (!instance_invariant || pad_cull_peers)) return nullptr;
            cached = std::move(built.msl);
            if (direct) pso.vertex_cull.native_instance_record = std::move(built.vertex_record);
            if (instance_invariant) {
                pso.vertex_cull.instance_invariant.store(true, std::memory_order_relaxed);
            }
            if (corner_draw && !share_cull_peers && !instance_consumer) {
                pso.vertex_cull.corner_msl_vertices = corner_vertices;
            }
        }
        desc.vertex_attributes.clear();
        desc.vertex_shader_msl = cached.str();
        specialize = false;
    }
    desc.vertex_stride = desc.vertex_buffer_strides[0];
    // A per-corner variant's vertex shader is already in the desc.
    std::string vertex_msl = cull_shader
                                 ? std::move(desc.vertex_shader_msl)
                                 : pso.vs->msl.str();
    std::string fragment_msl = pso.ps->present ? pso.ps->msl.str() : std::string();
    // The cull index pass only writes indexes: no primitive reaches the
    // rasterizer.
    if (cull_index || instance_producer) fragment_msl.clear();
    if (statistics) {
        // PIPELINE_STATISTICS: the same translations as the pipeline's,
        // plus the vertex capture the clipper counts from and the pixel
        // shader's invocation count.
        ShaderVariantOptions vertex{};
        vertex.capture_rasterized = true;
        vertex.vertex_input_unpack_uint1010102 =
            vs_options.vertex_input_unpack_uint1010102;
        vertex.vertex_input_component_types =
            vs_options.vertex_input_component_types;
        vertex.vertex_pulling = vs_options.vertex_pulling;
        vertex.vertex_pull = vs_options.vertex_pull;
        std::vector<u32> registers;
        vertex.capture_registers = &registers;
        CompiledShader built;
        // A vertex shader the capture cannot express (an early return, no
        // outputs) draws as before: its CPrimitives are then unmeasured
        // (statistics_clip invalid), never invented.
        pso.statistics_capture_registers.clear();
        pso.statistics_clip.own() = {};
        if (compile_shader(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex, built,
                           "ExecuteCommandLists", pso.root.get(),
                           D3D12_SHADER_VISIBILITY_VERTEX, nullptr,
                           &vertex) == S_OK &&
            !registers.empty()) {
            vertex_msl = std::move(built.msl);
            specialize = false;
            pso.statistics_capture_registers = registers;
            const auto container = parse_kept(pso.vs->bytecode);
            pso.statistics_clip.own() = ::vitreo::graphics::stats_clip_layout_of(
                container.output_signature, registers, 0);
        }
        if (pso.ps->present) fragment_msl = statistics_fragment(pso);
    }
    if (specialize) {
        // The pipeline's own vertex shader with other vertex inputs: the
        // same root signature and descriptor bindings, which the draw binds.
        if (pso.converted_vs_msl.empty()) {
            ShaderVariantOptions vertex{};
            vertex.vertex_input_unpack_uint1010102 =
                vs_options.vertex_input_unpack_uint1010102;
            vertex.vertex_input_component_types =
                vs_options.vertex_input_component_types;
            vertex.vertex_pulling = vs_options.vertex_pulling;
            vertex.vertex_pull = vs_options.vertex_pull;
            vertex.vertex_direct = !pso.general_program;
            CompiledShader built;
            if (compile_shader(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex, built,
                               "ExecuteCommandLists", pso.root.get(),
                               D3D12_SHADER_VISIBILITY_VERTEX, nullptr,
                               &vertex) != S_OK ||
                built.msl.empty()) {
                unimplemented("ExecuteCommandLists",
                              "a vertex shader that does not translate for its input "
                              "layout's formats (its draws are skipped)");
                return nullptr;
            }
            pso.converted_vs_msl = std::move(built.msl);
            pso.converted_vs_record = std::move(built.vertex_record);
        }
        vertex_msl = pso.converted_vs_msl.str();
    }
    desc.vertex_shader_msl = std::move(vertex_msl);
    desc.fragment_shader_msl = std::move(fragment_msl);
    desc.vertex_math_mode = pso.vs->math_mode;
    desc.fragment_math_mode = pso.ps->math_mode;
    desc.preserve_invariance = pso.vs->preserve_invariance;
    desc.vertex_entry_point = "main0";
    desc.fragment_entry_point = "main0";
    apply_color_state(state, pso.ps->present, desc);
    // D3D11.3 17.10 / Learn D3D12_DEPTH_STENCIL_DESC1: DepthEnable FALSE
    // turns the depth test and depth writes off, StencilEnable FALSE the
    // stencil test and writes, DepthBoundsTestEnable FALSE the bounds test.
    // With all three off no draw of this PSO reads or writes the
    // depth-stencil view, so a pass of only such draws may leave it off.
    desc.depth_free_twin = desc.depth_attachment && !state.depth_enable &&
                           !state.stencil_enable && !state.depth_bounds_test;
    desc.input_primitive_class = primitive_class(state.topology_type);
    // The index pass draws one point per triangle: a triangle list of
    // fewer than three vertices is no primitive, and Metal need not run
    // the vertex function for it.
    if (cull_index) {
        desc.input_primitive_class = ::vitreo::graphics::BackendPrimitiveClass::Point;
    }
    desc.cache_key = key ^ pso.serial ^ (statistics ? 0x57A7C0ull : 0ull) ^
                     (dynamic ? 0xD1A5D1A5ull : 0ull) ^ (cull_index ? 0xC0111DE8ull : 0ull) ^
                     (cull_decode ? 0xDEC0DE00ull : 0ull) ^
                     (native_instance_cull ? 0xC0111A58ull : 0ull) ^
                     (produce_args ? 0xC0111B01ull : 0ull) ^
                     (consume_args ? 0xC0111B02ull : 0ull) ^
                     (share_cull_peers ? 0xC0115A4Eull : 0ull) ^
                     (pad_cull_peers ? 0xC0115A50ull : 0ull);
    if (cull_index || instance_producer) desc.rasterization_enabled = false;
    // Made by the build, not by a draw afterwards.
    desc.compile_on_caller =
        pso.deferred && !pso.deferred->finished.load(std::memory_order_acquire);
    if (build_scratch().libraries_only) {
        m_backend.precompile_pipeline_functions(desc);
        build_scratch().libraries_stored = true;
        return nullptr;
    }
    auto pipeline = m_backend.create_pipeline(desc);
    if (!pipeline || !pipeline->valid()) {
        // The dynamic form is an optimisation: its draws fall back to the
        // stride variants, which name their own failure.
        if (native_instance_cull) {
            d3d12_diag("native instance cull pipeline refused; using per-corner culling: %s",
                       ::vitreo::graphics::last_pipeline_failure().c_str());
        } else if (corner_vertices != 0) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::fprintf(stderr,
                             "[d3d12] cull-in-draw variant refused (capture path "
                             "kept): Metal refused the pipeline: %s\n",
                             ::vitreo::graphics::last_pipeline_failure().c_str());
            }
        } else if (!dynamic) {
            d3d12_dropped("the draws of PSO 0x%llx: Metal refused its render pipeline: %s",
                          static_cast<unsigned long long>(pso.address),
                          ::vitreo::graphics::last_pipeline_failure().c_str());
        }
        return nullptr;
    }
    if (desc.dynamic_vertex_strides && !pipeline->dynamic_vertex_strides()) return nullptr;
    if (dynamic) {
        pso.dynamic_stream_mask = 0;
        for (const auto& attribute : desc.vertex_attributes) {
            if (attribute.buffer_index < 32) {
                pso.dynamic_stream_mask |= 1u << attribute.buffer_index;
            }
        }
    }
    return pipeline;
}

std::string Frontend::statistics_fragment(PipelineState& pso) {
    if (!pso.statistics_fragment_tried) {
        pso.statistics_fragment_tried = true;
        pso.statistics_pixels = false;
        LogicOpVariant logic{};
        ShaderVariantOptions pixel{};
        pixel.count_pixel_invocations = true;
        pixel.primitive_id_varying = pso.mesh.active;
        pixel.color_output_mask = color_output_mask(pso.graphics);
        pixel.dual_source_blending = dual_source_blending(pso.graphics);
        pixel.single_sample = single_sample(pso.graphics);
        CompiledShader counted;
        // Translated at replay: with this pipeline's SV_ViewID (a view of a
        // view-instanced pipeline), not the build's (0 by now), and its mesh
        // linkage.
        const u32 saved_view = build_scratch().view_id;
        const std::array<u8, 32> saved_split = build_scratch().primitive_split;
        build_scratch().view_id = pso.view_id;
        build_scratch().primitive_split = pso.mesh.active ? pso.mesh.ms_layout->ps_primitive_split
                                                  : std::array<u8, 32>{};
        if (pso.ps->present &&
            logic_op_variant(pso.graphics, logic, "ExecuteCommandLists") ==
                S_OK &&
            compile_shader(pso.ps->bytecode, ::vitreo::graphics::ShaderStage::Fragment,
                           counted, "ExecuteCommandLists", pso.root.get(),
                           D3D12_SHADER_VISIBILITY_PIXEL, &logic, &pixel,
                           // A raster-emulated pixel shader keeps its
                           // coverage test in the counting translation.
                           pso.raster.active ? &pso.raster.ps : nullptr) ==
                S_OK) {
            pso.statistics_fragment_msl = std::move(counted.msl);
            pso.statistics_pixels = true;
        }
        build_scratch().view_id = saved_view;
        build_scratch().primitive_split = saved_split;
    }
    // Uncounted, the pixel shader draws as before and PSInvocations is
    // reported unmeasured.
    return pso.statistics_pixels ? pso.statistics_fragment_msl.str() : pso.ps->msl.str();
}

::vitreo::graphics::BackendComputePipeline* Frontend::statistics_kernel(
    const char* entry_point) {
    auto& slot = m_stats_kernels[entry_point];
    if (!slot) {
        static const std::string msl = ::vitreo::graphics::pipeline_stats_msl();
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_shader_msl = msl;
        desc.compute_entry_point = entry_point;
        desc.cache_key = std::hash<std::string>{}(msl) ^
                         std::hash<std::string>{}(entry_point);
        slot = m_backend.create_compute_pipeline(desc);
    }
    return slot && slot->valid() ? slot.get() : nullptr;
}

::vitreo::graphics::BackendComputePipeline* Frontend::indirect_count_kernel() {
    // Lists translate on several threads at once.
    std::lock_guard<std::recursive_mutex> hold(m_variant_mutex);
    if (!m_indirect_count) {
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_entry_point = ::vitreo::graphics::kIndirectCountEntryPoint;
        desc.compute_shader_msl = ::vitreo::graphics::indirect_count_msl();
        desc.cache_key = 0x1D1C0047ull;
        m_indirect_count = m_backend.create_compute_pipeline(desc);
    }
    return m_indirect_count && m_indirect_count->valid()
               ? m_indirect_count.get()
               : nullptr;
}

namespace {

constexpr u64 kLoweredScratchChunkBytes = u64{32} << 20;
constexpr u64 kLoweredScratchAlign = 256;

/// GPU-private memory for a chunk that holds @p bytes; null when there is none.
std::unique_ptr<::vitreo::graphics::BackendHeap> lowered_scratch_heap(
    ::vitreo::graphics::GraphicsBackendDevice& backend, u64 bytes, u64& size) {
    ::vitreo::graphics::BackendHeapDesc desc{};
    desc.size = std::max(kLoweredScratchChunkBytes, (bytes + 0xFFFFFu) & ~u64{0xFFFFF});
    desc.cpu_visible = false;
    desc.buffers_only = true;
    auto heap = backend.create_heap(desc);
    if (!heap || heap->buffer() == nullptr) return nullptr;
    size = desc.size;
    return heap;
}

}  // namespace

bool Frontend::lowered_scratch(u64 bytes, ::vitreo::graphics::BackendBuffer*& buffer,
                               u64& offset) {
    // Completed memory kept for reuse beyond that in use, a window's worth
    // (Replayer::hoist_window); more is freed. Keeping less would allocate
    // it again every frame, and the GPU maps new memory before it runs.
    constexpr u64 kIdleBytesKept = u64{256} << 20;
    const u64 generation = m_backend.recording_generation();
    if (generation == 0 || bytes == 0) return false;
    bytes = (bytes + kLoweredScratchAlign - 1) & ~(kLoweredScratchAlign - 1);
    std::lock_guard lock(m_lowered_scratch_mutex);
    LoweredScratchPool& pool = m_lowered_scratch[m_independent_work ? 1 : 0];
    auto& chunks = pool.chunks;
    const auto done = [&](const LoweredScratchChunk& chunk) {
        return chunk.generation == 0 || m_backend.generation_complete(chunk.generation);
    };
    usize& current = pool.current;
    if (current >= chunks.size() || chunks[current].used + bytes > chunks[current].size) {
        current = ~usize{0};
        u64 idle = 0;
        for (usize i = 0; i < chunks.size();) {
            // Rewound (used 0: lowered_scratch_rewind) or finished on the GPU.
            const bool free = chunks[i].used == 0 || done(chunks[i]);
            if (!free) {
                ++i;
                continue;
            }
            if (current == ~usize{0} && chunks[i].size >= bytes) {
                chunks[i].used = 0;
                current = i;
                ++i;
                continue;
            }
            if (done(chunks[i]) && (idle += chunks[i].size) > kIdleBytesKept) {
                chunks.erase(chunks.begin() + static_cast<std::ptrdiff_t>(i));
                if (current != ~usize{0} && current > i) --current;
                continue;
            }
            ++i;
        }
        if (current == ~usize{0}) {
            LoweredScratchChunk chunk;
            chunk.heap = lowered_scratch_heap(m_backend, bytes, chunk.size);
            if (!chunk.heap) return false;
            chunks.push_back(std::move(chunk));
            current = chunks.size() - 1;
        }
    }
    LoweredScratchChunk& chunk = chunks[current];
    buffer = chunk.heap->buffer();
    offset = chunk.used;
    chunk.used += bytes;
    chunk.generation = generation;
    return true;
}

void Frontend::lowered_scratch_rewind() {
    std::lock_guard lock(m_lowered_scratch_mutex);
    LoweredScratchPool& pool = m_lowered_scratch[m_independent_work ? 1 : 0];
    for (LoweredScratchChunk& chunk : pool.chunks) chunk.used = 0;
    pool.current = pool.chunks.empty() ? ~usize{0} : 0;
}

bool Frontend::translated_scratch(TranslatedScratch& at, u64 bytes,
                                  ::vitreo::graphics::BackendBuffer*& buffer, u64& offset) {
    if (bytes == 0) return false;
    bytes = (bytes + kLoweredScratchAlign - 1) & ~(kLoweredScratchAlign - 1);
    std::lock_guard lock(m_lowered_scratch_mutex);
    auto& chunks = m_translated_scratch;
    while (at.chunk < chunks.size() && chunks[at.chunk].size - at.used < bytes) {
        ++at.chunk;
        at.used = 0;
    }
    if (at.chunk >= chunks.size()) {
        LoweredScratchChunk chunk;
        chunk.heap = lowered_scratch_heap(m_backend, bytes, chunk.size);
        if (!chunk.heap) return false;
        at = {chunks.size(), 0};
        chunks.push_back(std::move(chunk));
    }
    buffer = chunks[at.chunk].heap->buffer();
    offset = at.used;
    at.used += bytes;
    return true;
}

const ::vitreo::graphics::BackendBuffer* Frontend::null_constants() {
    std::call_once(m_null_constants_once, [&] {
        // Also a heap window's buffer of zeros.
        const std::array<u8, ::vitreo::graphics::kDescriptorHeapWindowZeroBytes> zeros{};
        ::vitreo::graphics::BackendBufferDesc desc{};
        desc.byte_width = zeros.size();
        desc.constant_buffer = true;
        m_null_constants = m_backend.create_buffer(desc, zeros.data());
        if (m_null_constants && !m_null_constants->valid()) m_null_constants.reset();
    });
    return m_null_constants.get();
}

std::unique_ptr<::vitreo::graphics::BackendBuffer> Frontend::take_lowered_small(
    const void* data, usize bytes) {
    std::array<u8, kLoweredSmallBytes> words{};
    if (bytes > words.size()) return nullptr;
    if (data != nullptr) std::memcpy(words.data(), data, bytes);
    std::unique_ptr<::vitreo::graphics::BackendBuffer> block;
    {
        std::lock_guard lock(m_lowered_small_mutex);
        if (!m_lowered_small.empty() &&
            m_backend.generation_complete(m_lowered_small.front().generation)) {
            block = std::move(m_lowered_small.front().buffer);
            m_lowered_small.pop_front();
        }
    }
    if (block && block->update(0, words.data(), words.size())) return block;
    ::vitreo::graphics::BackendBufferDesc desc{};
    desc.byte_width = words.size();
    desc.shader_resource = true;
    desc.unordered_access = true;
    block = m_backend.create_buffer(desc, words.data());
    return block && block->valid() ? std::move(block) : nullptr;
}

void Frontend::return_lowered_small(
    std::vector<std::unique_ptr<::vitreo::graphics::BackendBuffer>>& blocks) {
    // Commands recorded so far may name them; 0: the backend tracks no
    // generations, so nothing says when they are idle.
    const u64 generation = m_backend.recording_generation();
    if (generation != 0) {
        std::lock_guard lock(m_lowered_small_mutex);
        for (auto& block : blocks) {
            if (m_lowered_small.size() >= kLoweredSmallKept) break;
            m_lowered_small.push_back({std::move(block), generation});
        }
    }
    blocks.clear();
}

void Frontend::add_lowered_feedback(
    std::shared_ptr<::vitreo::graphics::BackendBuffer> resolved, u64 generation) {
    std::lock_guard lock(m_lowered_feedback_mutex);
    m_lowered_feedback.push_back({std::move(resolved), generation});
}

void Frontend::poll_lowered_feedback() {
    std::lock_guard lock(m_lowered_feedback_mutex);
    auto& list = m_lowered_feedback;
    for (usize i = 0; i < list.size();) {
        const auto& entry = list[i];
        if (entry.generation != 0 &&
            !m_backend.generation_complete(entry.generation)) {
            ++i;
            continue;
        }
        std::array<u32, ::vitreo::graphics::IA_RESOLVED_WORDS> words{};
        if (entry.resolved &&
            entry.resolved->read(0, words.data(), sizeof(words)) &&
            words[::vitreo::graphics::IA_RESOLVED_OVERFLOW] != 0) {
            if (m_lowered_record_capacity >= (1u << 24)) {
                unimplemented("ExecuteCommandLists",
                              "an indirect geometry / tessellation draw needs "
                              "more captured vertices than the size limit "
                              "allows; it is dropped");
            } else {
                m_lowered_record_capacity = m_lowered_record_capacity * 4u;
                std::fprintf(stderr,
                             "[vitreo] d3d12: an indirect geometry / "
                             "tessellation draw needed more than the captured "
                             "vertices it was sized for; that draw was "
                             "dropped, capacity now %u\n",
                             m_lowered_record_capacity.load());
            }
        }
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(i));
    }
}

::vitreo::graphics::BackendComputePipeline* Frontend::ia_replicate_kernel() {
    // Parallel-replay workers reach this at once.
    std::lock_guard<std::recursive_mutex> variant_hold(m_variant_mutex);
    if (!m_ia_replicate) {
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_entry_point = ::vitreo::graphics::kIaReplicateEntryPoint;
        desc.compute_shader_msl = ::vitreo::graphics::ia_replicate_msl();
        m_ia_replicate = m_backend.create_compute_pipeline(desc);
    }
    return m_ia_replicate && m_ia_replicate->valid() ? m_ia_replicate.get() : nullptr;
}

::vitreo::graphics::BackendComputePipeline* Frontend::ia_resolve_kernel() {
    // Parallel-replay workers reach this at once.
    std::lock_guard<std::recursive_mutex> variant_hold(m_variant_mutex);
    if (!m_ia_resolve) {
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_entry_point = ::vitreo::graphics::kIaResolveEntryPoint;
        desc.compute_shader_msl = ::vitreo::graphics::ia_resolve_msl();
        desc.cache_key = 0x1A7E5020ull;  // cut_mode
        m_ia_resolve = m_backend.create_compute_pipeline(desc);
    }
    return m_ia_resolve && m_ia_resolve->valid() ? m_ia_resolve.get() : nullptr;
}

::vitreo::graphics::BackendPipeline* Frontend::capture_variant(
    PipelineState& pso,
    const std::array<u32, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS>& strides,
    bool relative) {
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    u64 key = 1469598103934665603ull;
    for (u32 stride : strides) key = (key ^ stride) * 1099511628211ull;
    if (relative) key = (key ^ 0x5E1A71u) * 1099511628211ull;
    if (auto found = pso.capture_variants.find(key);
        found != pso.capture_variants.end()) {
        return found->second.get();
    }
    // A refusal is remembered (the draws that need it are skipped) and
    // reported once per reason, instead of rebuilt at every draw.
    const auto refuse_variant = [&](const std::string& why)
        -> ::vitreo::graphics::BackendPipeline* {
        pso.capture_variants.emplace(key, nullptr);
        unimplemented("ExecuteCommandLists", ("a vertex-capture pipeline: " + why).c_str());
        return nullptr;
    };
    ::vitreo::graphics::frame_profile::Scope profile_compile(
        ::vitreo::graphics::frame_profile::Time::VariantCompile);
    if (::vitreo::graphics::frame_profile::enabled()) {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::VariantCompiles);
    }
    const GraphicsState& state = pso.graphics;
    ::vitreo::graphics::BackendPipelineDesc desc{};
    ::vitreo::graphics::DxbcTranslationOptions options{};
    options.view_id = pso.view_id;
    {
        const auto container = parse_kept(pso.vs->bytecode);
        guard_flat_stage(container, options);
    }
    options.capture_vertex_outputs_to_buffer = true;
    options.capture_draw_relative = relative;
    // pso.capture->msl keys records by the raw vertex id.
    bool specialize = relative;
    std::array<unsigned, ::vitreo::graphics::BACKEND_MAX_VERTEX_BUFFERS> inferred{};
    for (const InputElement& element : state.input_layout) {
        const CompiledShader::Input* input = nullptr;
        for (const auto& candidate : pso.vs->inputs) {
            if (candidate.semantic_index == element.semantic_index &&
                semantic_equal(candidate.semantic, element.semantic)) {
                input = &candidate;
                break;
            }
        }
        if (input == nullptr) continue;
        if (state.vertex_pulling) {
            if (!vertex_pull_element_for(element, input->register_num,
                                         options)) {
                return refuse_variant("an input element vertex pulling cannot read");
            }
            specialize = true;
            continue;
        }
        ::vitreo::graphics::BackendVertexAttribute attribute{};
        attribute.shader_location = input->register_num;
        attribute.offset = element.aligned_offset;
        attribute.buffer_index = state.slot_stream[element.input_slot];
        attribute.format = d3d11::vertex_format_from_dxgi(element.format);
        attribute.storage_component_type =
            d3d11::vertex_storage_component_type(element.format);
        attribute.shader_component_type =
            input->component_type == 1u
                ? ::vitreo::graphics::BackendVertexComponentType::UInt
                : input->component_type == 2u
                      ? ::vitreo::graphics::BackendVertexComponentType::SInt
                      : ::vitreo::graphics::BackendVertexComponentType::Float;
        if (attribute.format == ::vitreo::graphics::BackendVertexFormat::UInt1010102 &&
            attribute.shader_location < 32) {
            options.vertex_input_unpack_uint1010102 |=
                1u << attribute.shader_location;
            specialize = true;
        } else if (attribute.storage_component_type !=
                       attribute.shader_component_type &&
                   attribute.shader_location <
                       options.vertex_input_component_types.size()) {
            specialize = true;
            options.vertex_input_component_types[attribute.shader_location] =
                attribute.storage_component_type ==
                        ::vitreo::graphics::BackendVertexComponentType::UInt
                    ? 1u
                    : attribute.storage_component_type ==
                              ::vitreo::graphics::BackendVertexComponentType::SInt
                          ? 2u
                          : 3u;
        }
        const unsigned stream = attribute.buffer_index;
        if (element.slot_class ==
            D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA) {
            desc.vertex_buffer_per_instance[stream] = true;
            desc.vertex_buffer_step_rates[stream] = element.step_rate;
        }
        inferred[stream] = std::max(
            inferred[stream],
            attribute.offset + d3d11::vertex_format_stride(attribute.format));
        desc.vertex_attributes.push_back(attribute);
    }
    for (unsigned stream = 0; stream < strides.size(); ++stream) {
        desc.vertex_buffer_strides[stream] = strides[stream];
        if (strides[stream] == 0 && inferred[stream] != 0) {
            desc.vertex_buffer_constant[stream] = true;
            desc.vertex_buffer_strides[stream] = inferred[stream];
        }
    }
    desc.vertex_stride = desc.vertex_buffer_strides[0];
    std::string vertex_msl = pso.capture->msl;
    if (specialize) {
        CompiledShader specialized;
        const FlatCompiled built =
            compile_flat(pso.vs->bytecode, ::vitreo::graphics::ShaderStage::Vertex,
                         options, specialized, "ExecuteCommandLists",
                         pso.root.get());
        if (built.hr != S_OK) {
            return refuse_variant("the specialized vertex shader does not translate");
        }
        vertex_msl = std::move(specialized.msl);
    }
    desc.vertex_shader_msl = std::move(vertex_msl);
    desc.vertex_math_mode = pso.capture->math_mode;
    desc.vertex_entry_point = "main0";
    desc.rasterization_enabled = false;
    desc.color_formats[0] = ::vitreo::graphics::PixelFormat::RGBA8Unorm;
    desc.color_format = desc.color_formats[0];
    desc.sample_count = 1;
    desc.cache_key = key ^ pso.serial ^ 0xCA97u;
    ::vitreo::graphics::last_pipeline_failure().clear();
    auto pipeline = m_backend.create_pipeline(desc);
    if (!pipeline || !pipeline->valid()) {
        const std::string& why = ::vitreo::graphics::last_pipeline_failure();
        return refuse_variant("Metal refuses it: " +
                              (why.empty() ? std::string("no backend reason") : why));
    }
    ::vitreo::graphics::BackendPipeline* raw = pipeline.get();
    pso.capture_variants.emplace(key, std::move(pipeline));
    return raw;
}

::vitreo::graphics::BackendPipeline* Frontend::passthrough_variant(
    PipelineState& pso, const SharedText& vertex_msl,
    std::unique_ptr<::vitreo::graphics::BackendPipeline>& slot,
    ::vitreo::graphics::BackendPrimitiveTopology topology, bool statistics) {
    // Parallel-replay workers form variants of one pipeline at once.
    std::lock_guard<std::recursive_mutex> variant_hold(variant_mutex(pso));
    if (slot) return slot.get();
    if (vertex_msl.empty()) return nullptr;
    if (pso.refused_variant_slots.contains(&slot)) return nullptr;
    ::vitreo::graphics::frame_profile::Scope profile_compile(
        ::vitreo::graphics::frame_profile::Time::VariantCompile);
    if (::vitreo::graphics::frame_profile::enabled()) {
        ::vitreo::graphics::frame_profile::add(::vitreo::graphics::frame_profile::Counter::VariantCompiles);
    }
    ::vitreo::graphics::BackendPipelineDesc desc{};
    desc.vertex_shader_msl = vertex_msl.str();
    desc.fragment_shader_msl =
        !pso.ps->present ? std::string()
        : statistics    ? statistics_fragment(pso)
                        : pso.ps->msl.str();
    // With no pixel shader, a raster-emulated pass C still needs its
    // coverage test (a conservative depth-only pass).
    if (!pso.ps->present && pso.raster.active) {
        desc.fragment_shader_msl =
            ::vitreo::graphics::generate_raster_emulation_fragment_msl(pso.raster.ps);
    }
    desc.fragment_math_mode = pso.ps->math_mode;
    desc.vertex_entry_point = ::vitreo::graphics::kGsPassthroughEntryPoint;
    desc.fragment_entry_point = "main0";
    desc.input_primitive_class = ::vitreo::graphics::primitive_class_of(topology);
    apply_color_state(pso.graphics, pso.ps->present, desc);
    // A raster-emulated pass C with no target rasterizes one sample.
    if (pso.raster.active && desc.attachmentless) desc.sample_count = 1;
    desc.cache_key = std::hash<std::string>{}(desc.vertex_shader_msl) ^ pso.serial ^
                     (statistics ? 0x57A7C0ull : 0ull);
    ::vitreo::graphics::last_pipeline_failure().clear();
    slot = m_backend.create_pipeline(desc);
    if (!slot || !slot->valid()) {
        const std::string& why = ::vitreo::graphics::last_pipeline_failure();
        unimplemented("ExecuteCommandLists",
                      ("a geometry pass-through pipeline Metal refuses: " +
                       (why.empty() ? std::string("no backend reason") : why))
                          .c_str());
        slot.reset();
        pso.refused_variant_slots.insert(&slot);
        return nullptr;
    }
    return slot.get();
}

::vitreo::graphics::BackendTexture2D* Frontend::capture_target() {
    // Parallel-replay workers reach this at once.
    std::lock_guard<std::recursive_mutex> variant_hold(m_variant_mutex);
    if (!m_capture_target) {
        ::vitreo::graphics::BackendTexture2DDesc desc{};
        desc.width = 1;
        desc.height = 1;
        desc.mip_levels = 1;
        desc.array_size = 1;
        desc.pixel_format = ::vitreo::graphics::PixelFormat::RGBA8Unorm;
        desc.render_target = true;
        m_capture_target = m_backend.create_texture_2d(desc, nullptr, 0);
    }
    return m_capture_target ? m_capture_target.get() : nullptr;
}

bool Frontend::tessellator_kernels(::vitreo::graphics::BackendComputePipeline*& patch,
                                   ::vitreo::graphics::BackendComputePipeline*& scan) {
    // Lists translate on several threads at once.
    std::lock_guard<std::recursive_mutex> hold(m_variant_mutex);
    if (!m_tess_patch || !m_tess_scan) {
        const std::string msl = ::vitreo::graphics::tess::tessellator_msl();
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_shader_msl = msl;
        desc.compute_entry_point = ::vitreo::graphics::tess::kTessPatchEntryPoint;
        desc.cache_key = 0x7E550A7Cull;
        m_tess_patch = m_backend.create_compute_pipeline(desc);
        desc.compute_entry_point = ::vitreo::graphics::tess::kTessScanEntryPoint;
        desc.cache_key = 0x7E550A7Dull;
        m_tess_scan = m_backend.create_compute_pipeline(desc);
    }
    patch = m_tess_patch.get();
    scan = m_tess_scan.get();
    return patch != nullptr && patch->valid() && scan != nullptr &&
           scan->valid();
}

bool Frontend::read_buffer_va(u64 va, void* out, usize bytes) {
    if (out == nullptr || bytes == 0) return false;
    const Memory* memory = memory_from_va(va);
    if (memory == nullptr || memory->backend == nullptr || va < memory->va ||
        va - memory->va > memory->size ||
        bytes > memory->size - (va - memory->va)) {
        return false;
    }
    const u64 offset = va - memory->va;
    if (memory->cpu_visible && memory->backend->host_pointer() != nullptr) {
        std::memcpy(out,
                    static_cast<const u8*>(memory->backend->host_pointer()) +
                        offset,
                    bytes);
        return true;
    }
    ::vitreo::graphics::BackendBuffer* buffer = memory->backend->buffer();
    return buffer != nullptr &&
           buffer->read(static_cast<usize>(offset), out, bytes);
}

bool Frontend::read_upload_va(u64 va, void* out, usize bytes, bool committed_only) {
    if (out == nullptr || bytes == 0) return false;
    const Memory* memory = memory_from_va(va);
    // D3D12_HEAP_TYPE_UPLOAD: the GPU only reads it (GENERIC_READ).
    const u64 size = memory == nullptr ? 0u
        : committed_only ? memory->committed_upload_bytes : memory->size;
    if (memory == nullptr || memory->backend == nullptr ||
        !memory->upload || !memory->cpu_visible ||
        (committed_only && memory->external_guest) ||
        memory->backend->host_pointer() == nullptr || va < memory->va ||
        va - memory->va > size || bytes > size - (va - memory->va)) {
        return false;
    }
    std::memcpy(out,
                static_cast<const u8*>(memory->backend->host_pointer()) +
                    (va - memory->va),
                bytes);
    return true;
}

::vitreo::graphics::BackendComputePipeline* Frontend::ia_cut_kernel() {
    // Parallel-replay workers reach this at once.
    std::lock_guard<std::recursive_mutex> variant_hold(m_variant_mutex);
    if (!m_ia_cut) {
        ::vitreo::graphics::BackendComputePipelineDesc desc{};
        desc.compute_entry_point = ::vitreo::graphics::kIaCutEntryPoint;
        desc.compute_shader_msl = ::vitreo::graphics::ia_cut_rewrite_msl();
        desc.cache_key = 0x1AC07001ull;
        m_ia_cut = m_backend.create_compute_pipeline(desc);
    }
    return m_ia_cut && m_ia_cut->valid() ? m_ia_cut.get() : nullptr;
}

void Frontend::create_compute_pipeline_state(
    Marshaler& m, Device& device, usize first,
    std::unique_ptr<PipelineState>* capture) {
    // CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC *,
    //     REFIID riid, void **ppPipelineState).
    constexpr const char* api = "ID3D12Device::CreateComputePipelineState";
    const GuestAddr desc = m.arg_ptr(first);
    const GuestAddr out = m.arg_ptr(first + 2);
    PipelineSource src{};
    PipelineRefusalScope report(*this, m, api);
    if (out != 0) (void)write_pointer(out, 0);
    if (desc == 0) {
        m.set_return(refuse(E_INVALIDARG, "%s: pDesc is NULL", api));
        return;
    }
    const auto& l = layout::D3D12_COMPUTE_PIPELINE_STATE_DESC[m_is_64bit];
    report.desc = desc;
    report.desc_size = l.size;
    report.src = &src;
    auto pso = std::make_unique<PipelineState>();
    pso->device = device.address;
    pso->compute = true;
    (void)read_pointer(desc + l.pRootSignature, src.root);
    src.cs = desc + l.CS;
    pso->node_mask = read_u32(desc + l.NodeMask);
    pso->flags = read_u32(desc + l.Flags);
    (void)read_pointer(desc + l.CachedPSO_pCachedBlob, src.cached_blob);
    (void)read_pointer(desc + l.CachedPSO_CachedBlobSizeInBytes,
                       src.cached_size);
    if (u32 error = build_pipeline_unlocked(src, *pso, api); error != S_OK) {
        m.set_return(error);
        return;
    }
    if (capture != nullptr) {
        // ID3D12PipelineLibrary's Load*: the library decides what to hand
        // out.
        *capture = std::move(pso);
        m.set_return(S_OK);
        return;
    }
    if (out == 0) {
        m.set_return(S_FALSE);
        return;
    }
    m.set_return(return_new_object(std::move(pso), m.arg_ptr(first + 1), out,
                                   m_lock.mode() == FrontendRwLock::Mode::Shared));
}

u32 Frontend::finish_compute_pipeline(PipelineState& pso, const char* api) {
    // build_pipeline_unlocked leaves the Metal compile to the build pool.
    if (build_scratch().defer_backend_for == &pso) return S_OK;
    return compile_compute_backend(pso, api);
}

u32 Frontend::compile_compute_backend(PipelineState& pso, const char* api) {
    ::vitreo::graphics::BackendComputePipelineDesc desc{};
    desc.compute_shader_msl = pso.cs->msl;
    desc.compute_entry_point = "main0";
    desc.math_mode = pso.cs->math_mode;
    ::vitreo::graphics::last_pipeline_failure().clear();
    pso.compute_pipeline = m_backend.create_compute_pipeline(desc);
    if (!pso.compute_pipeline || !pso.compute_pipeline->valid()) {
        // MSL the translator produced and Metal will not build.
        const std::string& why = ::vitreo::graphics::last_pipeline_failure();
        unimplemented(api, ("a compute pipeline Metal refuses: " +
                            (why.empty() ? std::string("no backend reason") : why))
                               .c_str());
        return E_INVALIDARG;
    }
    return S_OK;
}

/// create_pipeline_state: the alignment and size of a subobject's inner
/// struct. False for a type the stream does not know.
bool Frontend::stream_subobject_extent(u32 type, u64 pointer, u64& inner_align,
                                       u64& inner_size) {
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
        inner_align = inner_size = pointer;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
        inner_align = pointer;
        inner_size = layout::D3D12_SHADER_BYTECODE[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT:
        inner_align = pointer;
        inner_size = layout::D3D12_STREAM_OUTPUT_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        inner_size = layout::D3D12_BLEND_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        inner_size = layout::D3D12_RASTERIZER_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:
        inner_size = layout::D3D12_RASTERIZER_DESC1[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2:
        inner_size = layout::D3D12_RASTERIZER_DESC2[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        inner_size = layout::D3D12_DEPTH_STENCIL_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        inner_size = layout::D3D12_DEPTH_STENCIL_DESC1[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2:
        inner_size = layout::D3D12_DEPTH_STENCIL_DESC2[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT:
        inner_align = pointer;
        inner_size = layout::D3D12_INPUT_LAYOUT_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
        inner_size = layout::D3D12_RT_FORMAT_ARRAY[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        inner_size = layout::DXGI_SAMPLE_DESC[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO:
        inner_align = pointer;
        inner_size = layout::D3D12_CACHED_PIPELINE_STATE[m_is_64bit].size;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING:
        inner_align = pointer;
        inner_size = layout::D3D12_VIEW_INSTANCING_DESC[m_is_64bit].size;
        break;
    default:
        return false;
    }
    return true;
}

/// create_pipeline_state: one subobject at @p at. False when it is refused
/// (the return value is then set on @p m).
bool Frontend::read_stream_subobject(Marshaler& m, u32 type, GuestAddr at,
                                     PipelineSource& src, PipelineState& pso,
                                     GraphicsState& state, GuestAddr& elements,
                                     u32& element_count, const char* api) {
    switch (type) {
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE:
        (void)read_pointer(at, src.root);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: src.vs = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: src.ps = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: src.ds = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS: src.hs = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: src.gs = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: src.as = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS: src.ms = at; break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        // A CS subobject with no bytecode does not make the stream a
        // compute pipeline.
        if (shader_present(at)) src.cs = at;
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: {
        const auto& so = layout::D3D12_STREAM_OUTPUT_DESC[m_is_64bit];
        (void)read_pointer(at + so.pSODeclaration, src.so_declaration);
        src.stream_output_entries = read_u32(at + so.NumEntries);
        (void)read_pointer(at + so.pBufferStrides, src.so_strides);
        src.so_num_strides = read_u32(at + so.NumStrides);
        src.so_rasterized_stream = read_u32(at + so.RasterizedStream);
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
        read_blend(*this, at, state);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK:
        state.sample_mask = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER:
        read_rasterizer(*this, at, state);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1:
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: {
        // DESC1: DepthBias is a FLOAT. DESC2: LineRasterizationMode
        // replaces MultisampleEnable / AntialiasedLineEnable.
        const auto& r1 = layout::D3D12_RASTERIZER_DESC1[m_is_64bit];
        const auto& r2 = layout::D3D12_RASTERIZER_DESC2[m_is_64bit];
        const bool desc2 =
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2;
        state.fill_mode = read_u32(at + r1.FillMode);
        state.cull_mode = read_u32(at + r1.CullMode);
        state.front_ccw = read_u32(at + r1.FrontCounterClockwise) != 0;
        state.depth_bias = read_f32(at + r1.DepthBias);
        state.depth_bias_clamp = read_f32(at + r1.DepthBiasClamp);
        state.slope_scaled_depth_bias =
            read_f32(at + r1.SlopeScaledDepthBias);
        state.depth_clip = read_u32(at + r1.DepthClipEnable) != 0;
        if (desc2) {
            const u32 mode = read_u32(at + r2.LineRasterizationMode);
            state.multisample =
                mode >= D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_WIDE;
            state.narrow_quad_line =
                mode == D3D12_LINE_RASTERIZATION_MODE_QUADRILATERAL_NARROW;
            state.antialiased_line =
                mode == D3D12_LINE_RASTERIZATION_MODE_ALPHA_ANTIALIASED;
            state.forced_sample_count = read_u32(at + r2.ForcedSampleCount);
            state.conservative = read_u32(at + r2.ConservativeRaster);
        } else {
            state.multisample = read_u32(at + r1.MultisampleEnable) != 0;
            state.antialiased_line =
                read_u32(at + r1.AntialiasedLineEnable) != 0;
            state.forced_sample_count = read_u32(at + r1.ForcedSampleCount);
            state.conservative = read_u32(at + r1.ConservativeRaster);
        }
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL:
        read_depth_stencil(*this, at, false, state);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1:
        read_depth_stencil(*this, at, true, state);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: {
        // Per-face stencil masks: one pair unless OPTIONS14
        // IndependentFrontAndBackStencilRefMaskSupported, which the caps
        // pass reports FALSE (Learn, D3D12_DEPTH_STENCIL_DESC2).
        const auto& d2 = layout::D3D12_DEPTH_STENCIL_DESC2[m_is_64bit];
        const auto byte = [&](GuestAddr a) -> u8 {
            const auto v = m_memory.read_u8(a);
            return v.is_ok() ? v.value() : 0;
        };
        state.depth_enable = read_u32(at + d2.DepthEnable) != 0;
        state.depth_write_mask = read_u32(at + d2.DepthWriteMask);
        state.depth_func = read_u32(at + d2.DepthFunc);
        state.stencil_enable = read_u32(at + d2.StencilEnable) != 0;
        state.front = {read_u32(at + d2.FrontFace_StencilFailOp),
                       read_u32(at + d2.FrontFace_StencilDepthFailOp),
                       read_u32(at + d2.FrontFace_StencilPassOp),
                       read_u32(at + d2.FrontFace_StencilFunc)};
        state.back = {read_u32(at + d2.BackFace_StencilFailOp),
                      read_u32(at + d2.BackFace_StencilDepthFailOp),
                      read_u32(at + d2.BackFace_StencilPassOp),
                      read_u32(at + d2.BackFace_StencilFunc)};
        state.stencil_read_mask = byte(at + d2.FrontFace_StencilReadMask);
        state.stencil_write_mask = byte(at + d2.FrontFace_StencilWriteMask);
        state.depth_bounds_test =
            read_u32(at + d2.DepthBoundsTestEnable) != 0;
        if (state.stencil_enable &&
            (byte(at + d2.BackFace_StencilReadMask) !=
                 state.stencil_read_mask ||
             byte(at + d2.BackFace_StencilWriteMask) !=
                 state.stencil_write_mask)) {
            m.set_return(refuse(E_INVALIDARG,
                                "%s: DEPTH_STENCIL2 back-face stencil masks differ "
                                "from the front (IndependentFrontAndBackStencil"
                                "RefMaskSupported is FALSE)",
                                api));
            return false;
        }
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
        const auto& il = layout::D3D12_INPUT_LAYOUT_DESC[m_is_64bit];
        (void)read_pointer(at + il.pInputElementDescs, elements);
        element_count = read_u32(at + il.NumElements);
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE:
        state.strip_cut = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        state.topology_type = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
        const auto& rt = layout::D3D12_RT_FORMAT_ARRAY[m_is_64bit];
        for (u32 index = 0; index < 8; ++index) {
            state.rtv_formats[index] =
                read_u32(at + rt.RTFormats + index * 4);
        }
        state.num_render_targets = read_u32(at + rt.NumRenderTargets);
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
        state.dsv_format = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC:
        state.sample_count = read_u32(at);
        state.sample_quality = read_u32(at + 4);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        pso.node_mask = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
        const auto& c = layout::D3D12_CACHED_PIPELINE_STATE[m_is_64bit];
        (void)read_pointer(at + c.pCachedBlob, src.cached_blob);
        (void)read_pointer(at + c.CachedBlobSizeInBytes, src.cached_size);
        break;
    }
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
        pso.flags = read_u32(at);
        break;
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
        const auto& vi = layout::D3D12_VIEW_INSTANCING_DESC[m_is_64bit];
        src.view_instancing_present = true;
        src.view_instances = read_u32(at + vi.ViewInstanceCount);
        (void)read_pointer(at + vi.pViewInstanceLocations,
                           src.view_locations);
        src.view_flags = read_u32(at + vi.Flags);
        break;
    }
    default:
        break;
    }
    return true;
}

/// create_pipeline_state: walk the subobject stream into @p src, @p pso and
/// @p state. False when it is refused (the return value is then set on @p m).
bool Frontend::parse_pipeline_stream(Marshaler& m, GuestAddr stream,
                                     GuestAddr stream_size, PipelineSource& src,
                                     PipelineState& pso, GraphicsState& state,
                                     GuestAddr& elements, u32& element_count,
                                     const char* api) {
    // Each subobject is D3DX12's `alignas(void*) { TYPE; Inner; }`: the
    // inner struct at its natural alignment after the 4-byte type, the whole
    // rounded up to a pointer (d3dx12_pipeline_state_stream.h).
    const u64 pointer = m_is_64bit ? 8u : 4u;
    const auto align = [](u64 v, u64 a) { return (v + a - 1) / a * a; };
    u64 seen = 0;
    u64 cursor = 0;
    while (cursor < stream_size) {
        if (stream_size - cursor < 4) {
            m.set_return(refuse(E_INVALIDARG,
                                "%s: stream ends inside a subobject type at byte %llu of %llu",
                                api, static_cast<unsigned long long>(cursor),
                                static_cast<unsigned long long>(stream_size)));
            return false;
        }
        const u32 type = read_u32(stream + cursor);
        u64 inner_align = 4;
        u64 inner_size = 4;
        if (!stream_subobject_extent(type, pointer, inner_align, inner_size)) {
            m.set_return(refuse(E_INVALIDARG, "%s: unknown subobject type %u at byte %llu",
                                api, type, static_cast<unsigned long long>(cursor)));
            return false;
        }
        // Learn (D3D12_PIPELINE_STATE_STREAM_DESC): each subobject type at
        // most once.
        if ((seen & (1ull << type)) != 0) {
            m.set_return(refuse(E_INVALIDARG, "%s: subobject type %u appears twice", api,
                                type));
            return false;
        }
        seen |= 1ull << type;
        const u64 inner_offset = align(cursor + 4, inner_align);
        const u64 next = align(inner_offset + inner_size, pointer);
        if (inner_offset + inner_size > stream_size) {
            m.set_return(refuse(E_INVALIDARG,
                                "%s: subobject type %u (%llu bytes at %llu) runs past "
                                "SizeInBytes %llu",
                                api, type, static_cast<unsigned long long>(inner_size),
                                static_cast<unsigned long long>(inner_offset),
                                static_cast<unsigned long long>(stream_size)));
            return false;
        }
        const GuestAddr at = stream + inner_offset;
        if (!read_stream_subobject(m, type, at, src, pso, state, elements,
                                   element_count, api)) {
            return false;
        }
        cursor = next;
    }
    return true;
}

void Frontend::create_pipeline_state(
    Marshaler& m, Device& device, usize first,
    std::unique_ptr<PipelineState>* capture) {
    // ID3D12Device2::CreatePipelineState(const D3D12_PIPELINE_STATE_STREAM_DESC
    //     *pDesc, REFIID riid, void **ppPipelineState).
    constexpr const char* api = "ID3D12Device2::CreatePipelineState";
    const GuestAddr desc = m.arg_ptr(first);
    const GuestAddr out = m.arg_ptr(first + 2);
    PipelineSource src{};
    PipelineRefusalScope report(*this, m, api);
    if (out != 0) (void)write_pointer(out, 0);
    if (desc == 0) {
        m.set_return(refuse(E_INVALIDARG, "%s: pDesc is NULL", api));
        return;
    }
    const auto& sl = layout::D3D12_PIPELINE_STATE_STREAM_DESC[m_is_64bit];
    GuestAddr stream_size = 0;
    GuestAddr stream = 0;
    (void)read_pointer(desc + sl.SizeInBytes, stream_size);
    (void)read_pointer(desc + sl.pPipelineStateSubobjectStream, stream);
    report.desc = desc;
    report.desc_size = sl.size;
    report.stream = stream;
    report.stream_size = stream_size;
    report.src = &src;
    if (stream_size == 0 || stream == 0) {
        m.set_return(refuse(E_INVALIDARG, "%s: SizeInBytes %llu / stream 0x%llx", api,
                            static_cast<unsigned long long>(stream_size),
                            static_cast<unsigned long long>(stream)));
        return;
    }
    auto pso = std::make_unique<PipelineState>();
    pso->device = device.address;
    pso->from_stream = true;
    GraphicsState& state = pso->graphics;
    default_graphics_state(state);
    GuestAddr elements = 0;
    u32 element_count = 0;
    if (!parse_pipeline_stream(m, stream, stream_size, src, *pso, state, elements,
                               element_count, api)) {
        return;
    }
    pso->compute = src.cs != 0;
    report.input_elements = elements;
    report.input_element_count = element_count;
    if (pso->compute) {
        // A compute stream ignores the graphics defaults.
        state = GraphicsState{};
    } else if (u32 error = read_input_layout(m, elements, element_count, state);
               error != S_OK) {
        m.set_return(error);
        return;
    }
    if (u32 error = build_pipeline_unlocked(src, *pso, api); error != S_OK) {
        m.set_return(error);
        return;
    }
    if (capture != nullptr) {
        // ID3D12PipelineLibrary's Load*: the library decides what to hand
        // out.
        *capture = std::move(pso);
        m.set_return(S_OK);
        return;
    }
    if (out == 0) {
        m.set_return(S_FALSE);
        return;
    }
    m.set_return(return_new_object(std::move(pso), m.arg_ptr(first + 1), out,
                                   m_lock.mode() == FrontendRwLock::Mode::Shared));
}

void Frontend::pipeline_state_method(Marshaler& m, PipelineState& pso,
                                     usize slot) {
    switch (slot) {
    case PipelineStateSlot::GetCachedBlob: {
        // GetCachedBlob(ID3DBlob **ppBlob): the blob a later creation passes
        // back as its CachedPSO (measured, a05 pso: nonempty, accepted for
        // the same description, E_INVALIDARG for another). It names the
        // description; the translation is redone (a cache may be used, the
        // contract does not promise a faster creation).
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) {
            m.set_return(E_POINTER);
            return;
        }
        (void)write_pointer(out, 0);
        std::array<u8, kCachedPsoBytes> blob{};
        std::memcpy(blob.data(), kCachedPsoMagic, 8);
        std::memcpy(blob.data() + 8, &kCachedPsoVersion, 4);
        std::memcpy(blob.data() + 16, &pso.cache_digest, 8);
        const GuestAddr address =
            m_create_blob ? m_create_blob(blob.data(), blob.size()) : 0;
        if (address == 0) {
            m.set_return(E_OUTOFMEMORY);
            return;
        }
        (void)write_pointer(out, address);
        m.set_return(S_OK);
        return;
    }
    default:
        unimplemented("ID3D12PipelineState", "slot");
        m.set_return(E_NOTIMPL);
        return;
    }
}

}  // namespace vitreo::winapi::d3d12
