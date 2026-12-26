// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file profile_switches.hpp
/// @brief Measurement switches read in more than one area, declared from
///        profile_switches.def: `switches::profile::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::profile {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/profile_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::profile
