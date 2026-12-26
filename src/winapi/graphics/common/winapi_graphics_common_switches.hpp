// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file winapi_graphics_common_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/common, declared from
///        winapi_graphics_common_switches.def: `switches::winapi_graphics_common::d3d11_lock_profile.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::winapi_graphics_common {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/common/winapi_graphics_common_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::winapi_graphics_common
