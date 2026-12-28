// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file spirv_to_msl.hpp
/// @brief SPIR-V → Metal Shading Language compiler wrapper using SPIRV-Cross.

#include "shader_types.hpp"
#include "shader_reflection.hpp"

#include <array>
#include <string_view>
#include <utility>
#include <vector>

namespace vitreo::graphics {

// =============================================================================
// MSL Compilation Options
// =============================================================================

/// What a descriptor set's slots are declared as in the shader.
///
/// Only affects the padding SPIRV-Cross inserts for slots the shader does not
/// declare. Every class occupies 8 bytes in a Tier-2 argument buffer -- a texture
/// and a sampler are each an `MTLResourceID`, a buffer is a 64-bit GPU address --
/// so the class changes what an absent slot is *spelled* as, never where the
/// next slot begins.
enum class MslDescriptorClass : u8 { Texture, Buffer, Sampler };

/// One descriptor set's argument-buffer layout.
///
/// Our DXBC translator assigns one set per D3D register space: 0 = b#,
/// 1 = t#, 2 = s#, 3 = u#. A set with `slot_count == 0` keeps its discrete
/// (flat) `[[buffer(n)]]` / `[[texture(n)]]` bindings.
struct MslArgumentBufferSet {
    u32 slot_count = 0;
    /// Metal buffer index the set's argument buffer binds at.
    u32 metal_buffer_index = 0;
    MslDescriptorClass slot_class = MslDescriptorClass::Texture;
};

inline constexpr usize MSL_DESCRIPTOR_SET_COUNT = 4;
/// Vulkan descriptor sets a pipeline layout may hold (maxBoundDescriptorSets):
/// every SPIR-V set SPIRV-Cross can make an argument buffer
/// (spirv_cross::kMaxArgumentBuffers). The vertex-pull table takes a set
/// the vertex shader itself does not declare (MslCompileOptions::
/// vulkan_vertex_pull_set).
inline constexpr usize MSL_VULKAN_DESCRIPTOR_SET_COUNT = 8;

/// What one Vulkan descriptor binding holds in its set's argument buffer.
enum class MslVulkanBindingKind : u8 {
    Buffer,         ///< UNIFORM/STORAGE_BUFFER(_DYNAMIC): GPU addresses.
    Texture,        ///< SAMPLED/STORAGE_IMAGE, INPUT_ATTACHMENT, texel buffers.
    Sampler,        ///< SAMPLER.
    SampledImage,   ///< COMBINED_IMAGE_SAMPLER: textures then samplers.
};

/// One VkDescriptorSetLayoutBinding's ids in its set's argument buffer: a
/// binding of `count` elements owns ids [first, first + count) (and, for a
/// combined image sampler, sampler ids [sampler_first, sampler_first + count)).
struct MslVulkanBinding {
    u32 binding = 0;
    u32 count = 0;
    MslVulkanBindingKind kind = MslVulkanBindingKind::Buffer;
    u32 first = 0;
    u32 sampler_first = 0;
};

/// A Vulkan descriptor set as one argument buffer (Vulkan frontend). The
/// ids are a contract with the host: every id of every binding of the
/// layout is registered, used by the shader or not, so two pipelines over
/// one layout agree. `buffer_size_slot` holds the address of the set's
/// buffer-size array (OpArrayLength): one u32 per id, the bound range.
struct MslVulkanSet {
    bool active = false;
    u32 metal_buffer_index = 0;
    u32 slot_count = 0;
    u32 buffer_size_slot = 0;
    std::vector<MslVulkanBinding> bindings;
};

/// OpDecorateString UserSemantic on a fragment shader's SampleMask input: it
/// is D3D's vCoverage, the pixel's raster coverage at pixel and at sample
/// frequency alike (Windows, d3d11_ps_uav_msaa_probe "sample": every
/// sample's invocation reads 0xf on a fully covered 4x pixel) -- which is
/// what Metal's [[sample_mask]] delivers to every per-sample invocation.
/// compile_spirv_to_msl then reads [[sample_mask]] unchanged instead of
/// SPIRV-Cross's sample-rate reduction to the invocation's own sample.
inline constexpr const char* kRasterCoverageSemantic =
    "vitreo.raster_coverage";

struct GsMeshLayout;  // msl_mesh_emit.hpp

struct MslCompileOptions {
    u32 msl_version = 30000;        // Metal 3.0: MTLResourceID descriptors
    u32 platform = 1;               // 0=iOS, 1=macOS
    /// Emit argument buffers for the sets named in `argument_buffer_sets`.
    ///
    /// Defaults to false: a shader compiled with argument buffers can only be
    /// fed by a backend that binds descriptor tables, so a caller that has not
    /// thought about it must get the flat path. This used to default to true
    /// while all three production call sites overrode it to false, which meant
    /// a new call site would silently have got bindings nothing could satisfy.
    bool argument_buffers = false;
    bool force_native_arrays = true;
    bool pad_fragment_output = false;
    /// Use the explicit SM4/5 sine error bound for internally marked Sin.
    bool bounded_dxbc_sine = false;
    /// Fragment: the output locations the MSL writes (bit n: [[color(n)]]).
    /// An output whose bit is clear is left out of the fragment's return
    /// struct: the pipeline has no colour attachment there (D3D12: an
    /// SV_Target past NumRenderTargets or with an UNKNOWN format, whose
    /// writes are discarded). All bits by default.
    u32 fragment_output_mask = 0xFFFFFFFFu;
    bool dual_source_blending = false; // Fragment locations 0/1 feed RT0 sources 0/1.
    /// Fragment: the pipeline has one sample a pixel, at its centre. A
    /// covered pixel then has all of its samples covered, so a centroid
    /// input is taken at the centre as a plain one is (D3D11.3 3.5.5), and
    /// is declared as one: Metal works a centroid out of the coverage first.
    bool single_sample = false;
    /// SubpassData inputs become Metal framebuffer fetch ([[color(n)]] at
    /// their InputAttachmentIndex): the D3D11 logic-op variant
    /// (DxbcTranslationOptions::logic_op). Apple GPUs only.
    bool framebuffer_fetch = false;
    /// Lower a precise (NoContraction) FAdd/FSub/FMul/Dot to an
    /// always_inline helper whose own contraction and reassociation are
    /// off, instead of SPIRV-Cross's optnone spvFAdd/spvFSub/vitreoFMul.
    /// The rest of the shader still contracts. Exact when the library is
    /// MTLMathModeSafe (no reassociation, INF/NaN kept): Safe alone still
    /// fuses a non-precise a*b+c, which D3D11.3 22.19.2 allows wherever
    /// refactoringAllowed is set. Measured on Apple silicon: a file-scope
    /// `#pragma clang fp contract(off)` is bit-identical to the optnone
    /// helpers and 2.2x faster, but it also refuses that legal FMA.
    bool precise_without_helpers = false;
    /// With `precise_without_helpers`: file-scope
    /// `#pragma clang fp contract(off)` and plain precise operators, so
    /// nothing in the shader fuses. D3D11.3 22.3.2, for a shader that has
    /// a precise op and whose global flags omit refactoringAllowed.
    bool fp_contract_off = false;
    /// OpFDiv becomes the GPU's own divide (`vitreoDivide`), not the
    /// correctly rounded one MTLMathModeSafe expands every `/` to. D3D11.3
    /// 3.1.3 and Vulkan's precision table allow a quotient 2.5 ulp, and
    /// neither `precise` nor NoContraction narrows that. Measured on an
    /// M4 Pro over 4M operand pairs: at most 2 ulp, zeros, infinities and
    /// NaN exact. `x / x` stays exact: programs test it against 1.
    /// The helper neither fuses nor refactors, so two vertex shaders with the
    /// same position code still agree bit for bit
    /// (ShaderAluGpu.GpuDivisionDoesNotDependOnItsSurroundings).
    bool gpu_division = false;
    static constexpr u32 default_buffer_size_buffer_index = 25;
    u32 buffer_size_buffer_index = default_buffer_size_buffer_index;
    /// Metal buffer index of the SPIR-V push-constant block (the D3D11
    /// frontend's 256-byte inline block: sampler LOD biases, border colours,
    /// buffer view sizes). The host binds it at
    /// BACKEND_INLINE_CONSTANT_BUFFER_INDEX (0) for every stage, so it is
    /// pinned here instead of left to SPIRV-Cross's next-free-index rule,
    /// which put it at buffer(5) behind argument buffers.
    u32 push_constant_buffer_index = 0;
    /// (descriptor set, binding) of every rasterizer-ordered UAV
    /// (DxbcResolvedBinding with `declaration.rasterizer_ordered`, from a
    /// translation with DxbcTranslationOptions::rasterizer_ordered_views).
    /// Each becomes a member of Metal raster order group 0 (MSL 2.0
    /// `[[raster_order_group(0)]]`): accesses to it from fragments that
    /// overlap one pixel happen in primitive submission order, which is the
    /// Learn "Rasterizer Order Views" guarantee. Empty for every D3D11 and
    /// non-ROV compile, which therefore emit exactly what they did before.
    std::vector<std::pair<u32, u32>> raster_ordered_bindings;
    /// Per-set argument-buffer layout, indexed by descriptor set. Ignored unless
    /// `argument_buffers` is set.
    std::array<MslArgumentBufferSet, MSL_DESCRIPTOR_SET_COUNT>
        argument_buffer_sets{};
    /// Vulkan descriptor sets (argument_buffers must be set). A set marked
    /// active here ignores argument_buffer_sets.
    std::array<MslVulkanSet, MSL_VULKAN_DESCRIPTOR_SET_COUNT> vulkan_sets{};
    /// The Vulkan vertex-pull buffers (spirv_vertex_pull.hpp) as the argument
    /// buffer of descriptor set `vulkan_vertex_pull_set`. Active only for
    /// Vulkan vertex shaders; a D3D translation keeps its own set-4 pull
    /// table.
    MslVulkanSet vulkan_vertex_pull{};
    /// The SPIR-V descriptor set of the vertex-pull buffers: one below
    /// MSL_VULKAN_DESCRIPTOR_SET_COUNT that the shader declares no resource
    /// in. A layout set of that number is then not registered (the shader
    /// reads nothing from it).
    u32 vulkan_vertex_pull_set = MSL_DESCRIPTOR_SET_COUNT;
    /// Dynamic UNIFORM/STORAGE_BUFFER bindings (set, binding), in the order of
    /// their offsets in the dynamic-offset buffer (SPIRV-Cross
    /// add_dynamic_buffer); bound at `dynamic_offsets_buffer_index`.
    std::vector<std::pair<u32, u32>> dynamic_buffers;
    /// The index of dynamic_buffers[i]'s first offset in that buffer (an
    /// arrayed binding of n descriptors reads n consecutive offsets from
    /// there, SPIRV-Cross base_index + element). Empty: i.
    std::vector<u32> dynamic_buffer_first_offsets;
    u32 dynamic_offsets_buffer_index = 23;
    /// Sample and write 1D images as one-row 2D textures (the Vulkan frontend
    /// stores a 1D image as a 2D texture of height 1).
    bool texture_1d_as_2d = false;
    /// A vertex shader of a pipeline that discards rasterization (Vulkan
    /// rasterizerDiscardEnable): a void Metal vertex function, as a render
    /// pipeline with rasterization disabled requires.
    bool disable_rasterization = false;
    /// Fragment, named-entry (Vulkan) compiles: the descriptor set of the
    /// fragment-invocation record apply_fragment_invocation_count added
    /// (binding 0), bound flat at BACKEND_FRAGMENT_STATISTICS_BUFFER_INDEX as
    /// the D3D pixel-statistics record is. A set past SPIRV-Cross's
    /// argument-buffer range, so no Vulkan set can hold it. ~0u: none.
    u32 vulkan_fragment_statistics_set = ~0u;
    /// Fragment: samples ANDed out of every fragment's coverage
    /// (VkPipelineMultisampleStateCreateInfo::pSampleMask; Metal pipelines
    /// have no static sample mask, so the shader writes [[sample_mask]]).
    u32 fixed_sample_mask = 0xFFFFFFFFu;
    /// Vertex: negate the output position's y (Vulkan clip space has +y
    /// down in framebuffer coordinates, Metal's +y up; SPIRV-Cross
    /// flip_vert_y). Window coordinates then match Vulkan's viewport
    /// transform exactly, negative viewport heights included.
    bool flip_vertex_y = false;
    /// PointSize is Metal's [[point_size]]. Off for a pipeline that draws no
    /// points: Metal refuses the attribute there, Vulkan and OpenGL ignore
    /// what the shader writes.
    bool point_size = true;
    /// Every specialization constant has its final value in the module
    /// (spirv_specialize.hpp): none becomes a Metal function constant, which
    /// nothing would give a value. Off where the pipeline sets them, as D3D's
    /// sampler features are (sampler_features.hpp).
    bool specialized = false;
    /// A D3D12 descriptor-heap window (DxbcTranslationOptions::heap_window):
    /// descriptor set `descriptor_set` (past the four register-space sets)
    /// is one argument buffer at `metal_buffer_index`: every array of the
    /// set starts at id(0) and aliases the others (Metal 3 argument-buffer
    /// aliasing), element k at id(k), so a shader's texture, buffer and
    /// constant-buffer windows all read the one heap. Each array is
    /// registered as one binding of its whole length -- padding a million
    /// slots one by one does not finish. Ignored unless
    /// `argument_buffers` is set; off for every D3D11 compile.
    struct HeapWindow {
        bool enabled = false;
        u32 descriptor_set = 0;
        u32 metal_buffer_index = 0;
    };
    HeapWindow heap_window{};
    /// Non-null: the SPIR-V is a mesh-lowered geometry shader
    /// (DxbcTranslationOptions::emulate_geometry_with_mesh), and its
    /// GLCompute entry is written as a [[mesh]] function with the object
    /// function beside it (msl_mesh_emit.hpp). A module without the
    /// Vitreo.MeshGS import, or with another entry model, is refused.
    const GsMeshLayout* mesh{nullptr};
    /// Non-null: the SPIR-V is a lowered D3D12 mesh or amplification shader
    /// (DxbcTranslationResult::mesh_stage, mesh_stage.hpp), whose GLCompute
    /// entry is written as the [[mesh]] or [[object]] function. A module
    /// without the Vitreo.Mesh import is refused.
    const struct MeshStageLayout* mesh_stage{nullptr};
    /// With mesh_stage: the 32-bit words of the payload the object function
    /// writes and the mesh function reads (0: a mesh function without one).
    u32 mesh_payload_words{0};
};

/// Bytes one descriptor occupies in a Tier-2 argument buffer.
///
/// Metal 3 descriptors are all 8 bytes: `MTLResourceID` for a texture or
/// sampler, `MTLGPUAddress` for a buffer. A table's slot N therefore begins at
/// `N * MSL_DESCRIPTOR_SLOT_BYTES`, which is the layout the host encodes to and
/// `DescriptorTable.ShaderReadsSlotsBeyondTheFlatTextureLimit` proves on a real
/// GPU rather than assuming.
inline constexpr usize MSL_DESCRIPTOR_SLOT_BYTES = 8;

// =============================================================================
// API
// =============================================================================

struct MslBufferInterface {
    /// Minimum size of each statically used SPIR-V block, in binding order.
    std::vector<usize> minimum_sizes;
    bool needs_buffer_sizes{false};
};

/// Compile SPIR-V binary to MSL source text.
/// Returns a CompiledShader with MSL source and reflection data.
/// On failure, returns a CompiledShader where valid() == false.
/// When entry_point is nonempty, require that exact SPIR-V name and stage.
/// On success, metal_entry_point receives the symbol emitted by the compiler.
/// When requested, push_constant_span receives the first byte and exclusive end
/// of the declared push-constant block, or {0, 0} for a shader without one.
[[nodiscard]] CompiledShader compile_spirv_to_msl(
    const u32* spirv_data,
    usize spirv_word_count,
    ShaderStage stage,
    const MslCompileOptions& options = {},
    std::string_view entry_point = {},
    std::string* metal_entry_point = nullptr,
    std::pair<usize, usize>* push_constant_span = nullptr,
    MslBufferInterface* buffer_interface = nullptr);

/// Extract reflection data from a SPIR-V module without compiling to MSL.
[[nodiscard]] ShaderReflection reflect_spirv(
    const u32* spirv_data,
    usize spirv_word_count);

/// True when a SPIR-V module asks for float results that must not be
/// refactored: a NoContraction or FPFastMathMode decoration, or a float
/// controls execution mode. Vulkan ("Precision and Operation of SPIR-V
/// Instructions"): without NoContraction an operation carries
/// AllowContract, AllowReassoc, AllowRecip and AllowTransform; without
/// SignedZeroInfNanPreserve also NSZ, NotInf and NotNaN. The answer is for
/// the whole module, as Metal's math mode is for the whole library.
[[nodiscard]] bool spirv_requires_exact_math(const u32* spirv_data,
                                             usize spirv_word_count) noexcept;

/// True when the generated MSL can express a memory fence that is not also
/// a threadgroup rendezvous (MSL 3.2 atomic_thread_fence, macOS 15+). D3D
/// sync without _t needs one wherever threads may diverge.
[[nodiscard]] bool msl_memory_fence_available() noexcept;

/// The helper definitions a precise add, subtract, multiply and dot
/// lower to (MslCompileOptions::precise_without_helpers without
/// fp_contract_off), exactly as compile_spirv_to_msl emits them. For tests
/// that check the helpers' arithmetic on the device.
[[nodiscard]] std::string msl_precise_helper_source();

/// The helper MslCompileOptions::gpu_division lowers OpFDiv to, exactly as
/// compile_spirv_to_msl emits it. For tests.
[[nodiscard]] std::string msl_gpu_division_helper_source();

} // namespace vitreo::graphics
