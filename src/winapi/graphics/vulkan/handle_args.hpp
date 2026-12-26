// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include "winapi/core/marshaler.hpp"

#include <vitreo/common.hpp>

/// @file handle_args.hpp
/// @brief Reading non-dispatchable Vulkan handles from a guest call.

namespace vitreo::winapi::vulkan_args {

/// Read a non-dispatchable Vulkan handle (or any VkDeviceSize) from the
/// argument list. These are always 64-bit on both bitnesses, unlike
/// dispatchable handles; on x86 stdcall one occupies two stack slots, so a
/// single arg() would take only its low half and shift every later argument.
[[nodiscard]] inline u64 read_handle64(Marshaler& m, usize& index) {
    if (m.cpu_is_64bit()) return m.arg(index++);
    const u64 low = m.arg(index++) & 0xFFFFFFFFULL;
    const u64 high = m.arg(index++) & 0xFFFFFFFFULL;
    return low | (high << 32);
}

} // namespace vitreo::winapi::vulkan_args
