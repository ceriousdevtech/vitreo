// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_pe_switches.hpp
/// @brief The runtime switches of src/core/pe, declared from
///        core_pe_switches.def: `switches::core_pe::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_pe {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/pe/core_pe_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_pe
