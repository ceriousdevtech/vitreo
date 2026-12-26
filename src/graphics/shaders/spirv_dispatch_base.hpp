// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <vector>

/// @file spirv_dispatch_base.hpp
/// @brief Base workgroup for vkCmdDispatchBase in a compute shader.
///
/// Vulkan spec "Dispatching Commands" (vkCmdDispatchBase): WorkgroupId
/// ranges over [base, base + count) and GlobalInvocationId is WorkgroupId *
/// WorkgroupSize + LocalInvocationId. The pass reads the base as a uvec3
/// member at byte `base_offset` of the push-constant block (adding the block
/// when the shader has none) and adds it to every load of WorkgroupId, and
/// base * WorkgroupSize to every load of GlobalInvocationId (whole vector or
/// one component through an access chain).

namespace vitreo::graphics {

/// A uvec3 uses 16-byte alignment and occupies the padded tail of the block.
inline constexpr u32 kDispatchBasePaddedBytes = 16;

struct DispatchBaseResult {
    std::vector<u32> words;
    std::string failure;
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

[[nodiscard]] DispatchBaseResult apply_dispatch_base(std::span<const u32> words, u32 base_offset);

/// Multiview (Vulkan spec "Multiview"): the shader's ViewIndex built-in reads
/// a uint at byte `offset` of the push-constant block instead (the draw is
/// recorded once per view with that view's index there). Unchanged when the
/// shader does not read ViewIndex.
[[nodiscard]] DispatchBaseResult apply_view_index(std::span<const u32> words, u32 offset);

/// Dual-source blending (Vulkan spec "Dual-Source Blending"): a pipeline
/// whose attachment-0 blend factors read SRC1 takes the second source from
/// the fragment output at Location 0, Index 1, and when the shader writes no
/// such output that source is undefined -- a valid pipeline. Metal refuses a
/// dual-source pipeline whose fragment function has no [[color(0),
/// index(1)]] output, so this declares one: a variable of the Location 0
/// output's type, initialized to zero. Unchanged when the shader already has
/// an Index 1 output.
[[nodiscard]] DispatchBaseResult apply_second_blend_source(std::span<const u32> words);

/// D3D's SV_Target0 and SV_Target1 supply the two sources of render target 0.
/// Route the latter to Location 0, Index 1 and supply a value for a source the
/// pixel shader leaves undefined so Metal can compile the pipeline.
[[nodiscard]] DispatchBaseResult apply_d3d_blend_sources(std::span<const u32> words);

/// Cull distances (Vulkan spec "Primitive Clipping" / CullDistance): a
/// primitive is discarded when, for some index i, every one of its vertices
/// has a negative CullDistance[i]. Metal has no cull distances, so the vertex
/// shader instead writes one flag per index -- 1 when that distance is
/// negative, -1e6 otherwise -- to its own NoPerspective outputs at Locations
/// first_location.., and the fragment shader discards a fragment whose
/// interpolated flag exceeds 0.5. Interpolating weights that sum to one, the
/// flag reaches 1 only when every vertex is culled; a vertex that is not
/// pulls it below 0.5 unless the sample sits within ~5e-7 of the opposite
/// edge. The CullDistance output itself is removed.
///
/// Number of CullDistance elements the vertex shader declares (0: none).
[[nodiscard]] u32 cull_distance_count(std::span<const u32> words);
/// One past the last Location used by the module's Output (vertex) or Input
/// (fragment) user variables, block members included.
[[nodiscard]] u32 interface_location_end(std::span<const u32> words, bool outputs);
[[nodiscard]] DispatchBaseResult apply_cull_distance_vertex(std::span<const u32> words, u32 first_location);
[[nodiscard]] DispatchBaseResult apply_cull_distance_fragment(std::span<const u32> words, u32 first_location,
                                                              u32 count);

/// Fragment-shader invocation counting (Vulkan spec "Pipeline Statistics
/// Queries", VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT:
/// "incremented each time the fragment shader is invoked"). On entry, before
/// anything of the guest shader runs, each subgroup's lowest non-helper lane
/// adds the subgroup's non-helper invocations to a 64-bit sum kept as {low,
/// high} 32-bit words (Metal has no 64-bit atomic add: the low word's wrap
/// carries into the high one) in a StorageBuffer at (`descriptor_set`,
/// binding 0). Helper invocations exist only for derivatives and are not
/// counted. A module below SPIR-V 1.3 is raised to 1.3 for the subgroup
/// operations (GroupNonUniformBallot), which every earlier construct keeps.
[[nodiscard]] DispatchBaseResult apply_fragment_invocation_count(std::span<const u32> words, u32 descriptor_set);

} // namespace vitreo::graphics
