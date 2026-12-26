// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file graphics_core_switches.hpp
/// @brief The runtime switches of src/graphics/common, declared from
///        graphics_core_switches.def: `switches::graphics_core::perf_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::graphics_core {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "graphics/common/graphics_core_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::graphics_core
