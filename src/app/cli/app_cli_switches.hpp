// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file app_cli_switches.hpp
/// @brief The runtime switches of src/app/cli, declared from
///        app_cli_switches.def: `switches::app_cli::dshow_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::app_cli {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "app/cli/app_cli_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::app_cli
