// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file runtime_process_switches.hpp
/// @brief The runtime switches of src/runtime/process, declared from
///        runtime_process_switches.def: `switches::runtime_process::gui_park_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::runtime_process {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "runtime/process/runtime_process_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::runtime_process
