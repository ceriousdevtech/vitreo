// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file winapi_system_switches.hpp
/// @brief The runtime switches of src/winapi/system (ntdll excepted), declared
///        from winapi_system_switches.def:
///        `switches::winapi_system::crypt32_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::winapi_system {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/system/winapi_system_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::winapi_system
