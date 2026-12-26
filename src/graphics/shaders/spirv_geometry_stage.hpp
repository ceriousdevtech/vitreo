// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "graphics/shaders/spirv_stage_record.hpp"

#include <vitreo/common.hpp>

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/// @file spirv_geometry_stage.hpp
/// @brief Vulkan geometry shaders on a GPU without a geometry stage.
///
/// Contract: Vulkan spec "Geometry Shading" (input primitives and vertex
/// counts, output primitives, OutputVertices, Invocations, EmitVertex /
/// EndPrimitive, "Geometry Shader Primitive Ordering": by input primitive,
/// then invocation, then emission), "Shader Interfaces" (Location /
/// Component assignment, built-in variables) and "Primitive Topologies"
/// (triangle and line strips, their vertex order and provoking vertex).
///
/// Metal has no geometry stage, so a pipeline with one runs in three
/// passes, all built from the guest's SPIR-V by the rewrites below:
///
///  A. The vertex shader (already vertex-pulled, spirv_vertex_pull.hpp) as a
///     compute kernel: one thread per (draw instance, index position). It
///     reads the index buffer itself, sets VertexIndex / InstanceIndex /
///     BaseVertex / BaseInstance / DrawIndex as the draw would, runs the
///     shader, and stores its outputs as one record.
///  B. The geometry shader as a compute kernel: one thread per (draw
///     instance, input primitive, invocation), in that order. Its inputs
///     are loaded from the records of the primitive's vertices; EmitVertex
///     stores the outputs as a record of the thread's region and appends
///     the list primitive the strip just completed to the thread's index
///     region; unused index slots name the dead vertex (record 0, outside
///     the clip volume), so the regions stay in order.
///  C. The geometry shader's output interface as a vertex shader that reads
///     record VertexIndex, drawn with the guest's fragment shader as an
///     indexed point / line / triangle LIST over the index regions.
///
/// A record is laid out as spirv_stage_record.hpp says.

namespace vitreo::graphics {

enum class GsInputPrimitive : u8 { Points, Lines, LinesAdjacency, Triangles, TrianglesAdjacency };
enum class GsOutputPrimitive : u8 { Points, LineStrip, TriangleStrip };

/// Vertices one input primitive of @p p hands the shader (spec "Geometry
/// Shader Input Primitives").
[[nodiscard]] constexpr u32 gs_input_vertices(GsInputPrimitive p) {
    switch (p) {
    case GsInputPrimitive::Points: return 1;
    case GsInputPrimitive::Lines: return 2;
    case GsInputPrimitive::LinesAdjacency: return 4;
    case GsInputPrimitive::Triangles: return 3;
    case GsInputPrimitive::TrianglesAdjacency: return 6;
    }
    return 0;
}

/// Vertices of one LIST primitive of an output type.
[[nodiscard]] constexpr u32 gs_list_vertices(GsOutputPrimitive p) {
    return p == GsOutputPrimitive::Points ? 1u : p == GsOutputPrimitive::LineStrip ? 2u : 3u;
}

/// Index slots one invocation needs for @p max_vertices emitted vertices as
/// list primitives: n points, n - 1 lines, n - 2 triangles at most.
[[nodiscard]] constexpr u32 gs_indices_per_invocation(GsOutputPrimitive p, u32 max_vertices) {
    switch (p) {
    case GsOutputPrimitive::Points: return max_vertices;
    case GsOutputPrimitive::LineStrip: return max_vertices >= 2 ? 2 * (max_vertices - 1) : 0;
    case GsOutputPrimitive::TriangleStrip: return max_vertices >= 3 ? 3 * (max_vertices - 2) : 0;
    }
    return 0;
}

struct GeometryStageInfo {
    GsInputPrimitive input{GsInputPrimitive::Triangles};
    GsOutputPrimitive output{GsOutputPrimitive::TriangleStrip};
    u32 max_vertices{0};
    u32 invocations{1};
    /// One past the highest Location the inputs or outputs use (0: none).
    u32 location_end{0};
    bool writes_point_size{false};
    bool writes_layer{false};
    bool writes_viewport_index{false};
    bool writes_primitive_id{false};
    [[nodiscard]] u32 input_vertices() const { return gs_input_vertices(input); }
    [[nodiscard]] u32 indices_per_invocation() const { return gs_indices_per_invocation(output, max_vertices); }
};

/// The geometry entry point @p entry's execution modes and interface;
/// nullopt with @p failure when it uses what this device does not offer
/// (multiple vertex streams need transformFeedback/geometryStreams) or the
/// module cannot be followed.
[[nodiscard]] std::optional<GeometryStageInfo> reflect_geometry_stage(std::span<const u32> words,
                                                                      std::string_view entry, std::string& failure);

/// One past the highest output Location of the vertex entry point @p entry
/// (0 when it has none); nullopt with @p failure when its outputs cannot be
/// recorded (a 16- or 64-bit component, an unknown built-in).
[[nodiscard]] std::optional<u32> vertex_output_location_end(std::span<const u32> words, std::string_view entry,
                                                            std::string& failure);

/// Whether the fragment entry point reads PrimitiveId, and the first input
/// Location it leaves free (where pass C can deliver the value the geometry
/// shader wrote, spec "PrimitiveId": with a geometry shader the fragment
/// shader reads what it wrote).
struct FragmentPrimitiveIdUse {
    bool reads{false};
    u32 free_location{0};
};
[[nodiscard]] std::optional<FragmentPrimitiveIdUse> fragment_primitive_id_use(std::span<const u32> words,
                                                                               std::string_view entry);

/// The records of a geometry pipeline: every Location below `locations`, and
/// every built-in (StageRecordLayout::whole).
struct GeometryRecordLayout {
    u32 locations{0};
    [[nodiscard]] u32 position_slot() const { return locations; }
    [[nodiscard]] u32 misc_slot() const { return locations + 1; }
    [[nodiscard]] u32 slots() const { return locations + 6; }
    [[nodiscard]] u32 words() const { return slots() * 4; }
};

/// Threads per threadgroup of the kernels.
inline constexpr u32 kGsKernelLocalSize = 64;

/// Bindings in the kernels' own descriptor set (GeometryKernelLayout::
/// descriptor_set), each a buffer of 32-bit words (the records: of slots).
/// They lie past every vertex-pull binding (0-32) of a vertex shader's pull
/// set.
inline constexpr u32 kGsBindingRecordsIn = 40;   ///< A writes, B reads
inline constexpr u32 kGsBindingParams = 41;      ///< kGsParam* words
inline constexpr u32 kGsBindingAssembly = 42;    ///< kGsHead* words, then the primitive table
inline constexpr u32 kGsBindingIndexData = 43;   ///< the guest's index buffer (A)
inline constexpr u32 kGsBindingRecordsOut = 44;  ///< B writes, C reads
inline constexpr u32 kGsBindingIndicesOut = 45;  ///< B writes, C's index buffer
inline constexpr u32 kGsBindingStatistics = 46;  ///< B adds: [0] invocations, [1] primitives, [2] clipped

/// Params words (host-written).
inline constexpr u32 kGsParamIndexed = 0;      ///< 1: an indexed draw
inline constexpr u32 kGsParamIndex32 = 1;      ///< 1: 32-bit indices
inline constexpr u32 kGsParamIndexBias = 2;    ///< bytes from the bound index data's word to the first index
inline constexpr u32 kGsParamRestart = 3;      ///< 1: primitive restart enabled
inline constexpr u32 kGsParamDrawIndex = 4;    ///< DrawIndex
inline constexpr u32 kGsParamStatistics = 5;   ///< kGsStatistics* bits: what B adds to the statistics words
inline constexpr u32 kGsParamThreads = 6;      ///< threads the kernel was dispatched for
inline constexpr u32 kGsParamWords = 8;
/// kGsParamStatistics bits.
inline constexpr u32 kGsStatisticsCount = 1;     ///< invocations and primitives
inline constexpr u32 kGsStatisticsClipping = 2;  ///< the primitives reach the clipper

/// Assembly header words (written by the assembly kernel, in command order).
inline constexpr u32 kGsHeadPositions = 0;     ///< index positions (vertices) per instance
inline constexpr u32 kGsHeadInstances = 1;
inline constexpr u32 kGsHeadPrimitives = 2;    ///< assembled primitives per instance
inline constexpr u32 kGsHeadFirst = 3;         ///< firstVertex, or firstIndex for an indexed draw
inline constexpr u32 kGsHeadVertexOffset = 4;  ///< vertexOffset of an indexed draw
inline constexpr u32 kGsHeadFirstInstance = 5;
inline constexpr u32 kGsHeadOverflow = 6;      ///< nonzero: the draw exceeds the buffers; nothing runs
inline constexpr u32 kGsHeadWords = 8;         ///< the table of positions, primitive-major, follows

struct GeometryKernelLayout {
    /// The descriptor set of the kernels' own buffers (the vertex shader's
    /// pull set for A; a set the geometry shader declares nothing in for B
    /// and C).
    u32 descriptor_set{4};
    GeometryRecordLayout records;
    /// B after tessellation: PrimitiveId is the patch's, which the
    /// evaluation shader's record carries (kernel form of
    /// spirv_tessellation_stage.hpp), not the assembled primitive's.
    bool primitive_id_from_records{false};
};

/// Pass A: the vertex-pulled vertex shader @p entry as a GLCompute kernel
/// (LocalSize kGsKernelLocalSize) storing its outputs to RecordsIn.
[[nodiscard]] StageRewriteResult rewrite_vertex_as_capture_kernel(std::span<const u32> words, std::string_view entry,
                                                                  const GeometryKernelLayout& layout);
/// Pass A into @p records, which may hold only the outputs the next stage
/// reads (a tessellation control shader's records).
[[nodiscard]] StageRewriteResult rewrite_vertex_as_capture_kernel(std::span<const u32> words, std::string_view entry,
                                                                  u32 descriptor_set,
                                                                  const StageRecordLayout& records);
/// Pass B: the geometry shader @p entry as a GLCompute kernel.
[[nodiscard]] StageRewriteResult rewrite_geometry_as_kernel(std::span<const u32> words, std::string_view entry,
                                                            const GeometryKernelLayout& layout);
/// Pass C: the geometry shader's outputs as a vertex shader reading
/// RecordsOut at VertexIndex. With @p primitive_id_location the PrimitiveId
/// it wrote is a flat int output there (rewrite_fragment_primitive_id).
[[nodiscard]] StageRewriteResult rewrite_geometry_as_passthrough_vertex(std::span<const u32> words,
                                                                        std::string_view entry,
                                                                        const GeometryKernelLayout& layout,
                                                                        std::optional<u32> primitive_id_location);
/// The fragment shader reading PrimitiveId as a flat input at @p location.
[[nodiscard]] StageRewriteResult rewrite_fragment_primitive_id(std::span<const u32> words, std::string_view entry,
                                                               u32 location);

} // namespace vitreo::graphics
