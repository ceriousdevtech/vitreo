// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file winapi_media_switches.hpp
/// @brief The runtime switches of src/winapi/media, declared from
///        winapi_media_switches.def: `switches::winapi_media::winmm_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::winapi_media {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/media/winapi_media_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::winapi_media
