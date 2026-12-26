// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file runtime_diagnostics_switches.hpp
/// @brief The runtime switches of src/runtime/diagnostics, declared from
///        runtime_diagnostics_switches.def: `switches::runtime_diagnostics::pctrace_range.c_str()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::runtime_diagnostics {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "runtime/diagnostics/runtime_diagnostics_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::runtime_diagnostics
