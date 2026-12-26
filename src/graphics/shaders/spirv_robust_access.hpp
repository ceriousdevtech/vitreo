// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <vector>

/// @file spirv_robust_access.hpp
/// @brief Bounds every buffer access of a SPIR-V module (robustBufferAccess).
///
/// Vulkan's robustBufferAccess (Vulkan spec, "Robust Buffer Access") requires
/// that a shader access through a uniform, storage or push-constant block
/// never reads or writes memory outside the bound descriptor range: loads
/// return a value from inside the range or zero, stores land inside the range
/// or are discarded. Metal gives no such guarantee, so the module is rewritten
/// before translation: every array, matrix and vector index of an
/// OpAccessChain/OpInBoundsAccessChain whose base lies in the Uniform,
/// StorageBuffer or PushConstant storage class is clamped to the last element.
/// A runtime array is bounded by OpArrayLength, which the MSL translation
/// derives from the descriptor's bound range.

namespace vitreo::graphics {

struct RobustAccessResult {
    std::vector<u32> words;  ///< The rewritten module (empty on failure).
    usize clamped_indices{0};  ///< Indices bounded by the pass.
    std::string failure;       ///< Why the module could not be rewritten.
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

/// Returns the module with every buffer-block index bounded. A module the pass
/// cannot prove safe (an access through a variable pointer it cannot follow,
/// a malformed instruction stream) fails with `failure` set.
[[nodiscard]] RobustAccessResult apply_robust_buffer_access(std::span<const u32> words);

} // namespace vitreo::graphics
