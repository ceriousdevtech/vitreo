// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file graphics_shared_switches.hpp
/// @brief Graphics switches read on both sides of the graphics stack, declared from
///        graphics_shared_switches.def: `switches::graphics_shared::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::graphics_shared {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/graphics_shared_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::graphics_shared
