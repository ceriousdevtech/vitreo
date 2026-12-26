// SPDX-License-Identifier: LGPL-2.1-only
/// @file runtime_shared_switches.cpp
/// @brief Defines and registers the switches of runtime_shared_switches.def. This is
///        the only translation unit that may define them.

#include "core/base/runtime_shared_switches.hpp"

namespace vitreo::switches::runtime_shared {

#define VITREO_SWITCH VITREO_SWITCH_DEFINE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DEFINE_VIEW
#include "core/base/runtime_shared_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

namespace {

constinit const Switch* const k_entries[] = {
#define VITREO_SWITCH VITREO_SWITCH_ADDRESS
#define VITREO_SWITCH_VIEW VITREO_SWITCH_ADDRESS
#include "core/base/runtime_shared_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW
};

constinit Area g_area{"core/base/runtime_shared", k_entries,
                      sizeof(k_entries) / sizeof(k_entries[0])};
// Listing only; reading a switch never depends on this having run.
const AreaRegistrar g_registrar{g_area};

}  // namespace

}  // namespace vitreo::switches::runtime_shared
