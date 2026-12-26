// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file gdi32_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/gdi32, declared from
///        gdi32_switches.def: `switches::gdi32::dump_window_fb.is_set()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::gdi32 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/gdi32/gdi32_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::gdi32
