// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_jit_switches.hpp
/// @brief The runtime switches of src/core/cpu/jit, declared from
///        core_jit_switches.def: `switches::core_jit::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_jit {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/cpu/jit/core_jit_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_jit
