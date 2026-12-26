// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d11_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/d3d11, declared from
///        d3d11_switches.def: `switches::d3d11::d3d11_gs_batch.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::d3d11 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/d3d11/d3d11_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::d3d11
