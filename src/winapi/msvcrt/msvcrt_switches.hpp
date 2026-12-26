// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file msvcrt_switches.hpp
/// @brief The runtime switches of src/winapi/msvcrt, declared from
///        msvcrt_switches.def: `switches::msvcrt::stdio_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::msvcrt {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/msvcrt/msvcrt_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::msvcrt
