// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

/// @file spirv_depth_bounds.hpp
/// @brief The depth bounds test (Vulkan depthBounds) in the fragment shader.
///
/// Contract: Vulkan spec "Depth Bounds Test": with depthBoundsTestEnable,
/// each sample's value already in the depth attachment, Za, is compared with
/// [minDepthBounds, maxDepthBounds]; outside the range the sample's coverage
/// is set to 0. The test comes before the stencil and depth tests, so a
/// sample it removes updates neither; without a depth aspect it passes.
///
/// Metal's own depth bounds test (setDepthTestMinBound, macOS 26) traps in
/// the driver of Apple9 GPUs (M3, M4), so the fragment shader runs it. The
/// rewritten shader reads Za from the depth attachment, or from a copy taken
/// before a draw that writes depth (binding 0 of
/// `descriptor_set`: a depth 2D array image, multisampled with more than
/// one sample, the layer the fragment is in), compares it with the bounds
/// (binding 1: a uniform block {float min; float max;}), discards a fragment
/// whose every sample failed, and ANDs the passing samples into SampleMask.
/// The shader's own code runs after that, from a new entry function.

namespace vitreo::graphics {

struct DepthBoundsResult {
    std::vector<u32> words;
    std::string failure;
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

/// Rewrites fragment entry point @p entry of a pipeline rasterizing
/// @p samples samples per pixel.
[[nodiscard]] DepthBoundsResult apply_depth_bounds_fragment(std::span<const u32> words, std::string_view entry,
                                                            u32 descriptor_set, u32 samples);

} // namespace vitreo::graphics
