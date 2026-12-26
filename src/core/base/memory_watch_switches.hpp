// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file memory_watch_switches.hpp
/// @brief Guest-memory and LOCK-path diagnostics read from core headers, declared from
///        memory_watch_switches.def: `switches::memory_watch::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::memory_watch {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/base/memory_watch_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::memory_watch
