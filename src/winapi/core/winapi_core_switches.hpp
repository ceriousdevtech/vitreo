// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file winapi_core_switches.hpp
/// @brief The runtime switches of src/winapi/core, declared from
///        winapi_core_switches.def: `switches::winapi_core::log_thunkmap.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::winapi_core {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/core/winapi_core_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::winapi_core
