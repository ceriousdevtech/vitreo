// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ntdll_switches.hpp
/// @brief The runtime switches of src/winapi/system/ntdll, declared from
///        ntdll_switches.def: `switches::ntdll::handle_trace.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::ntdll {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/system/ntdll/ntdll_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::ntdll
