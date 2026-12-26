// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file advapi32_switches.hpp
/// @brief The runtime switches of src/winapi/advapi32, declared from
///        advapi32_switches.def: `switches::advapi32::log_registry.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::advapi32 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/advapi32/advapi32_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::advapi32
