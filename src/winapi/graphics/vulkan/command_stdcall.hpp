// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>

#include <string_view>
#include <utility>

/// @file command_stdcall.hpp
/// @brief x86 stdcall argument bytes of every Vulkan command, from the SDK.
///
/// Generated rows (tools/generate_vulkan_commands.py): each is the N of the
/// i686 decoration _vkName@N, i.e. the bytes the callee pops. A thunk export
/// takes its stdcall_bytes from here so a 64-bit handle or VkDeviceSize
/// argument (two stack slots) cannot be miscounted.

namespace vitreo::winapi::vulkan_commands {

struct CommandBytes {
    std::string_view name;
    u16 bytes;
    bool returns_result;  ///< The prototype returns VkResult.
};

inline constexpr CommandBytes TABLE[] = {
#include "winapi/graphics/vulkan/command_stdcall.inc"
};

/// Bytes for `name`, or 0 for a name the SDK does not declare.
[[nodiscard]] constexpr u16 stdcall_bytes(std::string_view name) {
    for (const auto& row : TABLE) {
        if (row.name == name) return row.bytes;
    }
    return 0;
}

/// Whether `name`'s prototype returns VkResult (false for an unknown name).
[[nodiscard]] constexpr bool returns_result(std::string_view name) {
    for (const auto& row : TABLE) {
        if (row.name == name) return row.returns_result;
    }
    return false;
}

} // namespace vitreo::winapi::vulkan_commands
