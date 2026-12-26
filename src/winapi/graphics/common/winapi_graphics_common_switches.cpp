// SPDX-License-Identifier: LGPL-2.1-only
/// @file winapi_graphics_common_switches.cpp
/// @brief Defines and registers the switches of winapi_graphics_common_switches.def. This is
///        the only translation unit that may define them.

#include "winapi/graphics/common/winapi_graphics_common_switches.hpp"

namespace vitreo::switches::winapi_graphics_common {

#define VITREO_SWITCH VITREO_SWITCH_DEFINE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DEFINE_VIEW
#include "winapi/graphics/common/winapi_graphics_common_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

namespace {

constinit const Switch* const k_entries[] = {
#define VITREO_SWITCH VITREO_SWITCH_ADDRESS
#define VITREO_SWITCH_VIEW VITREO_SWITCH_ADDRESS
#include "winapi/graphics/common/winapi_graphics_common_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW
};

constinit Area g_area{"winapi/graphics/common", k_entries,
                      sizeof(k_entries) / sizeof(k_entries[0])};
// Listing only; reading a switch never depends on this having run.
const AreaRegistrar g_registrar{g_area};

}  // namespace

}  // namespace vitreo::switches::winapi_graphics_common
