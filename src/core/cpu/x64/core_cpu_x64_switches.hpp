// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_cpu_x64_switches.hpp
/// @brief The runtime switches of src/core/cpu/x64, declared from
///        core_cpu_x64_switches.def: `switches::core_cpu_x64::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_cpu_x64 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/cpu/x64/core_cpu_x64_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_cpu_x64
