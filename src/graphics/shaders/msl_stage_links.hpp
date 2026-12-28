// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file msl_stage_links.hpp
/// @brief Values passed between the stages of a render pipeline, one by one
///
/// The translators declare what a vertex (or mesh) shader hands to the pixel
/// shader as D3D and Vulkan do, in registers of up to four components:
/// `float4 TEXCOORD0 [[user(locn5)]]`. Metal drops a member the pixel shader
/// does not read, but only as a whole: with one component read, all four are
/// written for every vertex, stored, and set up for every triangle. On Apple
/// GPUs that is half the vertex stage's time of a pass over small triangles
/// (M4 Pro, 4.6 M triangles: 14 of 20 components read take 4.1 ms as five
/// float4 and 2.9 ms as twenty floats).
///
/// So each component becomes a member of its own, `[[user(locn5_0)]]`,
/// `[[user(locn5_1)]]`, ... The values and their interpolation stay what they
/// were; every text compiled for a pipeline goes through here, so both sides
/// of a link always carry the same names.

#include <string>
#include <string_view>

namespace vitreo::graphics {

/// @p msl with every `[[user(locnN)]]` member of a stage's input or output
/// passed component by component. The structs the shader's own code works on
/// stay as they are; only the entry point's interface changes. Text without
/// such an interface comes back unchanged.
[[nodiscard]] std::string msl_with_scalar_stage_links(std::string_view msl);

/// Whether @p msl declares any such member.
[[nodiscard]] bool msl_has_stage_links(std::string_view msl) noexcept;

}  // namespace vitreo::graphics
