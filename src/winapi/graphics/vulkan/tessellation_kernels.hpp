// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "graphics/shaders/spirv_geometry_stage.hpp"
#include "graphics/shaders/spirv_tessellation_stage.hpp"

#include <array>
#include <cstddef>
#include <string>

/// @file tessellation_kernels.hpp
/// @brief The device's own kernels of tessellated draws (tessellation.cpp)
///        and the memory they share with the CPU.
///
/// A draw whose patch count only the GPU knows, and every draw through the
/// compute tessellator, takes its buffers from an arena on the GPU:
///
///   fill      sets words (the arena's counters, a query's record);
///   resolve   reads the draw's command, takes the records, patches and
///             factors, and writes the draw's words, tables and the
///             arguments of what follows;
///   patch     one thread per patch: counts its points and indices, or
///             writes them (tessellator.hpp);
///   place     prefix sums over the patches, takes the points, indices and
///             a geometry shader's buffers, and writes the arguments of the
///             evaluation, the geometry shader and the draw.

namespace vitreo::winapi::inline vulkan::tess_kernels {

/// Slots of a stage table: the ten stage buffers, then the size slot
/// (VulkanManager::kStageTable*).
inline constexpr u32 kTableSlots = 11;
inline constexpr u32 slot_of(u32 binding) { return binding - ::vitreo::graphics::kGsBindingRecordsIn; }

/// One draw's words and tables, in upload memory. The table of its vertex
/// kernel and of its control and evaluation shaders follows (kTable), with
/// the pull params and pulled bindings after its stage buffers.
struct DrawBlock {
    u32 head[::vitreo::graphics::kTessHeadWords];      ///< kGsHead*, kTessHead*
    u32 params[::vitreo::graphics::kGsParamWords];     ///< the vertex and control kernels'
    u32 after_params[::vitreo::graphics::kGsParamWords];  ///< the geometry kernel's
    /// A direct draw's VkDraw[Indexed]IndirectCommand.
    u32 command[5];
    u32 unused[3];
    /// What the kernels add to when no query counts the draw.
    u32 uncounted[8];
    /// {first point, first index} of each patch; the first index word.
    u64 counts, indices;
    u64 unused_words[6];
    /// The geometry kernel's and its draw's table.
    u64 after[kTableSlots + 1];
    u64 unused_table[4];
};
inline constexpr usize kTable = 384;
static_assert(sizeof(DrawBlock) == kTable);
static_assert(offsetof(DrawBlock, command) == 128 && offsetof(DrawBlock, uncounted) == 160 &&
              offsetof(DrawBlock, counts) == 192 && offsetof(DrawBlock, after) == 256);

/// Words of a draw's argument record. Apart from the DrawBlock: an indirect
/// dispatch must not take its arguments from a buffer it also binds.
inline constexpr u32 kArgsVertex = 0;    ///< dispatches: {groups, 1, 1}
inline constexpr u32 kArgsControl = 4;
inline constexpr u32 kArgsPatches = 8;   ///< the patch kernel, both times
inline constexpr u32 kArgsEvaluate = 12;
inline constexpr u32 kArgsGeometry = 16;
/// MTLDrawPatchIndirectArguments, or an indexed draw's.
inline constexpr u32 kArgsDraw = 20;
inline constexpr u32 kArgsWords = 32;

/// Words of an arena's control record.
inline constexpr u32 kControlUsed = 0;     ///< 16-byte slots taken
inline constexpr u32 kControlFactors = 1;  ///< factor units taken
inline constexpr u32 kControlMissing = 2;  ///< 64 KiB units draws did not get
inline constexpr u32 kControlWords = 4;
/// An arena begins with the factors of native draws, which name them by
/// patch: in units both factor records divide.
inline constexpr u32 kFactorUnitBytes = 24;
/// The part of the arena they get.
inline constexpr u64 kFactorShare = 8;

/// Inline constants of the resolve, patch and place kernels.
struct Setup {
    u64 draw;     ///< DrawBlock
    u64 args;     ///< kArgsWords
    u64 control;  ///< kControlWords
    u64 arena;
    u64 command;  ///< VkDraw[Indexed]IndirectCommand
    u32 arena_slots;
    u32 factor_units;
    u32 indexed;
    u32 index_elements;  ///< of the bound index buffer
    u32 control_points;  ///< patchControlPoints
    u32 input_slots;     ///< of a vertex record
    u32 patch_slots;
    u32 patches_per_group;
    u32 factor_words;
    u32 form;         ///< TessellationForm
    u32 domain;       ///< DXBC's: 1 isolines, 2 triangles, 3 quads
    u32 partitioning; ///< DXBC's: 1 integer, 3 fractional odd, 4 fractional even
    u32 primitive;    ///< DXBC's: 1 points, 2 lines, 3 cw, 4 ccw
    u32 evaluated_slots;  ///< of an evaluated vertex (Kernel form)
    u32 invocations;      ///< the geometry shader's
    u32 max_vertices;
    u32 indices;       ///< per invocation
    u32 record_slots;  ///< of its records
    u32 position_slot;
    u32 write;  ///< the patch kernel: 0 counts, 1 writes
};
static_assert(sizeof(Setup) == 120);

struct Fill {
    u64 address;
    u32 count;
    u32 unused;
    std::array<u32, 8> words;
};
static_assert(sizeof(Fill) == 48);

inline constexpr u32 kPatchThreads = 32;
inline constexpr u32 kPlaceThreads = 256;

enum class Kernel : u8 { Fill, Resolve, Patch, Place };
inline constexpr usize kKernels = 4;
[[nodiscard]] const char* entry_point(Kernel kernel);
/// The Metal source of @p kernel.
[[nodiscard]] std::string source(Kernel kernel);

} // namespace vitreo::winapi::vulkan::tess_kernels
