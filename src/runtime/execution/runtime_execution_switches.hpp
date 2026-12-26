// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file runtime_execution_switches.hpp
/// @brief The runtime switches of src/runtime/execution, declared from
///        runtime_execution_switches.def: `switches::runtime_execution::<id>.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::runtime_execution {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "runtime/execution/runtime_execution_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::runtime_execution
