// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <span>
#include <string>
#include <vector>

/// @file spirv_specialize.hpp
/// @brief Applies Vulkan specialization constants (VkSpecializationInfo).
///
/// Vulkan spec "Specialization Constants": a map entry gives the bytes of the
/// constant whose SpecId is `constant_id`. The scalar OpSpecConstant /
/// OpSpecConstantTrue / OpSpecConstantFalse with that SpecId take the value
/// as their default; composites and OpSpecConstantOp built from them follow.
/// A boolean reads a VkBool32 (any non-zero is true).

namespace vitreo::graphics {

struct Specialization {
    u32 constant_id{0};
    std::vector<u8> bytes;  ///< Exactly the constant's size (4 or 8; VkBool32 for bool).
};

struct SpecializeResult {
    std::vector<u32> words;
    std::string failure;
    [[nodiscard]] bool valid() const noexcept { return !words.empty(); }
};

[[nodiscard]] SpecializeResult apply_specialization(std::span<const u32> words,
                                                    std::span<const Specialization> values);

} // namespace vitreo::graphics
