// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file kernel32_switches.hpp
/// @brief The runtime switches of src/winapi/kernel32, declared from
///        kernel32_switches.def: `switches::kernel32::log_fileio.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::kernel32 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/kernel32/kernel32_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::kernel32
