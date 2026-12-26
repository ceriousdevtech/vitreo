// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file runtime_shared_switches.hpp
/// @brief Process-level switches read in more than one area, declared from
///        runtime_shared_switches.def: `switches::runtime_shared::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::runtime_shared {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/runtime_shared_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::runtime_shared
