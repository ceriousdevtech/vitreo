// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "graphics/shaders/spirv_stage_record.hpp"

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// @file spirv_tessellation_stage.hpp
/// @brief Vulkan tessellation control and evaluation shaders on Metal.
///
/// Contract: Vulkan spec "Tessellation" (tessellator patch discard and
/// spacing, the primitive generation of each domain), "Shader Interfaces"
/// and the SPIR-V execution modes of the two stages.
///
/// Metal has a fixed-function tessellator for triangle and quad patches, a
/// post-tessellation vertex function, and no control stage. A pipeline with
/// tessellation stages runs as:
///
///  1. The vertex shader as a compute kernel, one thread per control point
///     of the draw (rewrite_vertex_as_capture_kernel), into records.
///  2. The control shader as a compute kernel: one threadgroup runs
///     patches_per_group() patches, one thread per invocation, so its
///     OpControlBarrier is a threadgroup barrier. Its outputs are the
///     patch's block in the Patches buffer, written and read where the
///     shader does it; invocation 0 finally stores the patch's tessellation
///     factors.
///  3. The evaluation shader, in one of three forms:
///      Patch   the post-tessellation vertex function of Metal's
///              tessellator (triangle and quad domains, triangle output);
///      Vertex  a vertex shader over the points of the compute tessellator
///              (tessellator.hpp): isolines and point mode;
///      Kernel  a compute kernel over those points storing records for a
///              geometry shader (spirv_geometry_stage.hpp).
///
/// The instances of a draw are one run of patches: patch p of instance i is
/// patch i * patches + p, and every buffer below is indexed by it.
///
/// Records hold only what their reader reads: the control shader's inputs
/// and the evaluation shader's (and what the control shader reads back of
/// its own outputs).

namespace vitreo::graphics {

enum class TessDomain : u8 { Triangles, Quads, Isolines };
enum class TessSpacing : u8 { Equal, FractionalEven, FractionalOdd };

/// The tessellation execution modes of an entry point; a pipeline's two
/// stages may each give any of them.
struct TessellationModes {
    std::optional<TessDomain> domain;
    std::optional<TessSpacing> spacing;
    std::optional<bool> clockwise;
    bool point_mode{false};
    u32 output_vertices{0};
};

/// What a shader reads of the records of an earlier stage (or of its own).
struct TessellationReads {
    std::vector<u32> vertex_locations;  ///< ascending
    std::vector<u32> patch_locations;   ///< ascending
    bool position{false};
    bool misc{false};  ///< PointSize
    bool clip{false};
    bool cull{false};
    bool levels{false};  ///< TessLevelOuter / TessLevelInner
};

struct TessellationStageInfo {
    TessellationModes modes;
    TessellationReads inputs;
    /// A control shader's own outputs it reads back.
    TessellationReads outputs;
    /// Evaluation: one past the highest output Location (0: none).
    u32 output_location_end{0};
    /// Evaluation: built-ins it writes.
    bool writes_point_size{false};
};

enum class TessellationStage : u8 { Control, Evaluation };

/// The modes and reads of the entry point @p entry; nullopt with @p failure
/// when it uses what this device does not offer or cannot be followed.
[[nodiscard]] std::optional<TessellationStageInfo> reflect_tessellation_stage(std::span<const u32> words,
                                                                              std::string_view entry,
                                                                              TessellationStage stage,
                                                                              std::string& failure);

/// The pipeline's modes: what either stage says. Nullopt when they disagree
/// or neither names the domain or the output patch size (VUID-
/// VkGraphicsPipelineCreateInfo-pStages-00732 to -00735). A spacing or
/// vertex order neither names is GLSL's default (equal_spacing, ccw).
[[nodiscard]] std::optional<TessellationModes> merge_tessellation_modes(const TessellationModes& control,
                                                                        const TessellationModes& evaluation);

enum class TessellationForm : u8 { Patch, Vertex, Kernel };

/// The buffers of a pipeline's tessellation, as its three shaders agree on
/// them.
struct TessellationLayout {
    TessellationModes modes;  ///< merged
    TessellationForm form{TessellationForm::Patch};
    /// VkPipelineTessellationStateCreateInfo::patchControlPoints.
    u32 patch_control_points{0};
    /// The vertex shader's record.
    StageRecordLayout control_inputs;
    /// A patch's block: output_vertices records, the per-patch record, then
    /// (with `levels`) TessLevelOuter and TessLevelInner, a slot each.
    StageRecordLayout vertex_outputs;
    StageRecordLayout patch_outputs;
    bool levels{false};

    [[nodiscard]] u32 patch_record_slot() const { return modes.output_vertices * vertex_outputs.slots(); }
    [[nodiscard]] u32 levels_slot() const { return patch_record_slot() + patch_outputs.slots(); }
    [[nodiscard]] u32 patch_slots() const { return levels_slot() + (levels ? 2u : 0u); }
    /// Patches one threadgroup of the control kernel runs: whole SIMD
    /// groups for the small patches games use, never past 128 threads.
    [[nodiscard]] u32 patches_per_group() const {
        const u32 v = modes.output_vertices;
        return v <= 4 ? 32u : v >= 128 ? 1u : 128u / v;
    }
    /// 32-bit words of a patch's factors. Patch form: Metal's
    /// MTLTriangleTessellationFactorsHalf / MTLQuadTessellationFactorsHalf.
    /// Else the compute tessellator's floats: outer, then inner.
    [[nodiscard]] u32 factor_words() const {
        const bool half = form == TessellationForm::Patch;
        switch (*modes.domain) {
        case TessDomain::Triangles: return half ? 2u : 4u;
        case TessDomain::Quads: return half ? 3u : 6u;
        case TessDomain::Isolines: return 2u;
        }
        return 0;
    }
};

[[nodiscard]] TessellationLayout plan_tessellation(const TessellationStageInfo& control,
                                                   const TessellationStageInfo& evaluation,
                                                   const TessellationModes& modes, u32 patch_control_points,
                                                   TessellationForm form);

/// Bindings of the shaders' own buffers in their descriptor set, beside
/// kGsBinding* (spirv_geometry_stage.hpp): RecordsIn holds the vertex
/// shader's records, Params and Assembly the draw's words, Statistics the
/// query's. The Kernel form writes its records at RecordsOut.
inline constexpr u32 kTessBindingPatches = 47;  ///< the control kernel writes, evaluation reads (slots)
inline constexpr u32 kTessBindingFactors = 48;  ///< the control kernel writes (words)
inline constexpr u32 kTessBindingPoints = 49;   ///< the compute tessellator's points (slots)

/// Words of the Assembly header past kGsHead* (a tessellated draw's header
/// is kTessHeadWords long). 7 to 10 are what the tessellator's scan writes
/// (tessellator.hpp TESS_BLOCK_*).
inline constexpr u32 kTessHeadPoints = 7;
inline constexpr u32 kTessHeadIndices = 8;
inline constexpr u32 kTessHeadPrimitives = 9;
inline constexpr u32 kTessHeadOverflow = 10;
inline constexpr u32 kTessHeadPatches = 12;             ///< of all instances
inline constexpr u32 kTessHeadPatchesPerInstance = 13;  ///< at least 1
/// Patch form: the [[patch_id]] of the draw's first patch (its patch start).
inline constexpr u32 kTessHeadFirstPatch = 14;
inline constexpr u32 kTessHeadWords = 16;

/// Statistics words the control kernel adds to, after the geometry
/// kernel's three (kGsBindingStatistics): with kGsStatisticsCount the
/// patches and the evaluation invocations (the tessellator's points), with
/// kGsStatisticsClipping the primitives the tessellator generates (word 2).
inline constexpr u32 kTessStatisticsPatches = 3;
inline constexpr u32 kTessStatisticsEvaluations = 4;

/// The control shader @p entry as a GLCompute kernel, its buffers in
/// @p descriptor_set.
[[nodiscard]] StageRewriteResult rewrite_tessellation_control_as_kernel(std::span<const u32> words,
                                                                        std::string_view entry, u32 descriptor_set,
                                                                        const TessellationLayout& layout);

/// The evaluation shader @p entry in the layout's form: a
/// TessellationEvaluation (Patch), Vertex or GLCompute (Kernel) entry
/// point. With @p primitive_id_location it also writes the patch's
/// PrimitiveId as a flat int output there (rewrite_fragment_primitive_id).
[[nodiscard]] StageRewriteResult rewrite_tessellation_evaluation(std::span<const u32> words, std::string_view entry,
                                                                 u32 descriptor_set, const TessellationLayout& layout,
                                                                 std::optional<u32> primitive_id_location);

/// The record layout the Kernel form stores and a geometry kernel reads:
/// StageRecordLayout::whole(@p locations).
[[nodiscard]] StageRewriteResult rewrite_tessellation_evaluation_as_kernel(std::span<const u32> words,
                                                                           std::string_view entry, u32 descriptor_set,
                                                                           const TessellationLayout& layout,
                                                                           u32 locations);

} // namespace vitreo::graphics
