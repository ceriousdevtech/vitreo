// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_sync_switches.hpp
/// @brief The runtime switches of src/core/sync, declared from
///        core_sync_switches.def: `switches::core_sync::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_sync {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/sync/core_sync_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_sync
