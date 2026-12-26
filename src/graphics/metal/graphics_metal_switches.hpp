// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file graphics_metal_switches.hpp
/// @brief The runtime switches of src/graphics/metal, declared from
///        graphics_metal_switches.def: `switches::graphics_metal::gpu_profile.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::graphics_metal {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "graphics/metal/graphics_metal_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::graphics_metal
