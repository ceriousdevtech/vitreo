// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dwrite_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/dwrite, declared from
///        dwrite_switches.def: `switches::dwrite::dwrite_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::dwrite {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/dwrite/dwrite_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::dwrite
