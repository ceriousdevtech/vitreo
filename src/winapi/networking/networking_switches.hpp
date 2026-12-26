// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file networking_switches.hpp
/// @brief The runtime switches of src/winapi/networking, declared from
///        networking_switches.def: `switches::networking::tls_dump.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::networking {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/networking/networking_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::networking
