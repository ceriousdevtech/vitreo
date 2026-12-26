// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file user32_switches.hpp
/// @brief The runtime switches of src/winapi/user32, declared from
///        user32_switches.def: `switches::user32::ulw_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::user32 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/user32/user32_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::user32
