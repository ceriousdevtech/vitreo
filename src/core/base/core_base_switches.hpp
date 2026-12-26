// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_base_switches.hpp
/// @brief The runtime switches of src/core/base and src/core/math, declared from
///        core_base_switches.def: `switches::core_base::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_base {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/core_base_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_base
