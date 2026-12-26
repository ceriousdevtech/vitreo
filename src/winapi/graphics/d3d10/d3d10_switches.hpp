// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d10_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/d3d10, declared from
///        d3d10_switches.def: `switches::d3d10::d3d10.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::d3d10 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/d3d10/d3d10_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::d3d10
