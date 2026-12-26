// SPDX-License-Identifier: LGPL-2.1-only
/// @file core_cpu_x64_switches.cpp
/// @brief Defines and registers the switches of core_cpu_x64_switches.def. This is
///        the only translation unit that may define them.

#include "core/cpu/x64/core_cpu_x64_switches.hpp"

namespace vitreo::switches::core_cpu_x64 {

#define VITREO_SWITCH VITREO_SWITCH_DEFINE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DEFINE_VIEW
#include "core/cpu/x64/core_cpu_x64_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

namespace {

constinit const Switch* const k_entries[] = {
#define VITREO_SWITCH VITREO_SWITCH_ADDRESS
#define VITREO_SWITCH_VIEW VITREO_SWITCH_ADDRESS
#include "core/cpu/x64/core_cpu_x64_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW
};

constinit Area g_area{"core/cpu/x64", k_entries,
                      sizeof(k_entries) / sizeof(k_entries[0])};
// Listing only; reading a switch never depends on this having run.
const AreaRegistrar g_registrar{g_area};

}  // namespace

}  // namespace vitreo::switches::core_cpu_x64
