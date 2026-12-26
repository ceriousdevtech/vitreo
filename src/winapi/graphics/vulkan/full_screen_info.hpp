// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file full_screen_info.hpp
/// @brief The VK_EXT_full_screen_exclusive input structures, as
///        VkSwapchainCreateInfoKHR and VkPhysicalDeviceSurfaceInfo2KHR chain them.

#include <vitreo/common.hpp>
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/vulkan/instance_layout.hpp"

#include <optional>

namespace vitreo::winapi::inline vulkan {

struct FullScreenInfo {
    u32 mode{0};  // VkFullScreenExclusiveEXT; DEFAULT when absent
    std::optional<u64> monitor;
};

/// VkSurfaceFullScreenExclusiveInfoEXT and its Win32 companion in @p chain;
/// nullopt when they are invalid usage.
inline std::optional<FullScreenInfo> read_full_screen_info(Marshaler& m, GuestAddr chain) {
    namespace layout = vulkan_instance_layout;
    const bool wide = m.cpu_is_64bit();
    FullScreenInfo info;
    for (u32 i = 0; chain; ++i) {
        const auto kind = m.memory().read_u32(chain + layout::BaseOutStructure_sType(wide));
        const auto tail = m.read_ptr(chain + layout::BaseOutStructure_pNext(wide));
        if (!kind || !tail || i >= 64) return std::nullopt;
        if (kind.value() == layout::SurfaceFullScreenExclusiveInfoEXT_type) {
            const auto mode = m.memory().read_u32(
                chain + layout::SurfaceFullScreenExclusiveInfoEXT_fullScreenExclusive(wide));
            // fullScreenExclusive-parameter.
            if (!mode || mode.value() > layout::full_screen_exclusive_application_controlled) return std::nullopt;
            info.mode = mode.value();
        } else if (kind.value() == layout::SurfaceFullScreenExclusiveWin32InfoEXT_type) {
            const auto monitor = m.read_ptr(chain + layout::SurfaceFullScreenExclusiveWin32InfoEXT_hmonitor(wide));
            if (!monitor) return std::nullopt;
            info.monitor = monitor.value();
        }
        chain = tail.value();
    }
    // VUID-VkSwapchainCreateInfoKHR-pNext-02679 and
    // VUID-VkPhysicalDeviceSurfaceInfo2KHR-pNext-02672: an application that
    // controls the access itself names the monitor.
    if (info.mode == layout::full_screen_exclusive_application_controlled && !info.monitor) return std::nullopt;
    return info;
}

struct SurfaceQuery {
    u64 surface{0};
    std::optional<u64> monitor;
};

/// VkPhysicalDeviceSurfaceInfo2KHR at argument @p index.
inline std::optional<SurfaceQuery> surface_info2(Marshaler& m, usize index) {
    namespace layout = vulkan_instance_layout;
    const auto input = m.arg_ptr(index);
    const bool wide = m.cpu_is_64bit();
    if (!input) return std::nullopt;
    const auto type = m.memory().read_u32(input + layout::PhysicalDeviceSurfaceInfo2KHR_sType(wide));
    const auto next = m.read_ptr(input + layout::PhysicalDeviceSurfaceInfo2KHR_pNext(wide));
    const auto id = m.memory().read_u64(input + layout::PhysicalDeviceSurfaceInfo2KHR_surface(wide));
    if (!type || type.value() != layout::SurfaceInfo2_type || !next || !id) return std::nullopt;
    const auto full_screen = read_full_screen_info(m, next.value());
    if (!full_screen) return std::nullopt;
    return SurfaceQuery{id.value(), full_screen->monitor};
}

}  // namespace vitreo::winapi::inline vulkan
