// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file vulkan_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/vulkan, declared from
///        vulkan_switches.def: `switches::vulkan::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::vulkan {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/vulkan/vulkan_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::vulkan
