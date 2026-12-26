// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file winapi_common_switches.hpp
/// @brief The runtime switches of src/winapi/common, declared from
///        winapi_common_switches.def: `switches::winapi_common::write_sha1.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::winapi_common {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/common/winapi_common_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::winapi_common
