// SPDX-License-Identifier: LGPL-2.1-only
/// @file runtime_process_switches.cpp
/// @brief Defines and registers the switches of runtime_process_switches.def. This is the
///        only translation unit that may define them.

#include "runtime/process/runtime_process_switches.hpp"

namespace vitreo::switches::runtime_process {

#define VITREO_SWITCH VITREO_SWITCH_DEFINE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DEFINE_VIEW
#include "runtime/process/runtime_process_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

namespace {

constinit const Switch* const k_entries[] = {
#define VITREO_SWITCH VITREO_SWITCH_ADDRESS
#define VITREO_SWITCH_VIEW VITREO_SWITCH_ADDRESS
#include "runtime/process/runtime_process_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW
};

constinit Area g_area{"runtime/process", k_entries,
                      sizeof(k_entries) / sizeof(k_entries[0])};
// Listing only; reading a switch never depends on this having run.
const AreaRegistrar g_registrar{g_area};

}  // namespace

}  // namespace vitreo::switches::runtime_process
