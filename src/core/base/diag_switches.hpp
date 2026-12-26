// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file diag_switches.hpp
/// @brief Diagnostic log switches read in more than one area, declared from
///        diag_switches.def: `switches::diag::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::diag {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/diag_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::diag
