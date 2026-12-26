// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file core_memory_switches.hpp
/// @brief The runtime switches of src/core/memory, declared from
///        core_memory_switches.def: `switches::core_memory::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::core_memory {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "core/memory/core_memory_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::core_memory
