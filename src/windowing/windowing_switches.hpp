// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file windowing_switches.hpp
/// @brief The runtime switches of src/windowing, declared from
///        windowing_switches.def: `switches::windowing::main_hops.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::windowing {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "windowing/windowing_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::windowing
