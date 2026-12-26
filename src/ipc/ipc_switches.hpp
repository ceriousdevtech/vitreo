// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file ipc_switches.hpp
/// @brief The runtime switches of src/ipc, declared from
///        ipc_switches.def: `switches::ipc::dshow_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::ipc {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "ipc/ipc_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::ipc
