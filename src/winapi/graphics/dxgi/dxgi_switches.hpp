// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dxgi_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/dxgi, declared from
///        dxgi_switches.def: `switches::dxgi::dxgi_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::dxgi {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/dxgi/dxgi_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::dxgi
