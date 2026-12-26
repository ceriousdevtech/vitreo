// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_cpu_switches.hpp
/// @brief The runtime switches of src/core/cpu (outside jit/ and x64/), declared from
///        core_cpu_switches.def: `switches::core_cpu::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_cpu {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/cpu/core_cpu_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_cpu
