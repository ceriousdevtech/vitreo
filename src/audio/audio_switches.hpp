// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file audio_switches.hpp
/// @brief The runtime switches of src/audio, declared from
///        audio_switches.def: `switches::audio::dshow_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::audio {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "audio/audio_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::audio
