// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file metal_texture_bounds.hpp
/// @brief Whether this GPU treats out-of-range texture coordinates as D3D does.
///
/// D3D gives an unordered-access texture access past its view a result: a
/// load returns 0 in the format's components and the default in its missing
/// ones (0, 0, 0, 1), a store writes nothing (Learn, ld_uav_typed and
/// store_uav_typed). The translated shaders do not take that from Metal for
/// granted: they compare each coordinate with the texture's size -- unless
/// the self-test here finds that the GPU does the same on its own.

#include <vitreo/common.hpp>

#include <optional>
#include <string>

namespace vitreo::graphics {

struct TextureBoundsReport {
    /// The GPU ran every case. False: nothing is known.
    bool ran{false};
    /// Every access gave D3D's result.
    bool matches{false};
    u32 cases{0};
    /// The first difference, or why the test did not run.
    std::string detail;
};

/// Runs the self-test on @p device (an id<MTLDevice>): loads and stores just
/// outside, far outside and "negative" on every axis of 2D, 2D array and 3D
/// textures, through whole-texture, single-mip, slice-range, buffer-backed
/// and null views, for the formats a typed UAV can have. Every byte of the
/// textures is compared afterwards.
[[nodiscard]] TextureBoundsReport test_texture_bounds(void* device);

/// test_texture_bounds' verdict for @p device: the answer kept under
/// @p directory for this GPU and macOS build, or a new run whose answer is
/// kept there. An empty @p directory keeps nothing. False when the test
/// cannot run.
[[nodiscard]] bool ask_texture_bounds(void* device, const std::string& directory);

/// ask_texture_bounds beside the shader caches, once in this process. False
/// under Metal's shader validation, which reports every such access.
[[nodiscard]] bool texture_bounds_match_d3d(void* device);

/// Tests only: the answer texture_bounds_match_d3d gives from now on, or
/// nullopt for the device's own.
void set_texture_bounds_match_for_test(std::optional<bool> matches);

/// The file under @p directory that keeps the answer for @p device.
[[nodiscard]] std::string texture_bounds_answer_path(void* device,
                                                     const std::string& directory);

}  // namespace vitreo::graphics
