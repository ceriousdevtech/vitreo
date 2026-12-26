// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file com_switches.hpp
/// @brief The runtime switches of src/winapi/com, declared from
///        com_switches.def: `switches::com::dshow_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::com {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/com/com_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::com
