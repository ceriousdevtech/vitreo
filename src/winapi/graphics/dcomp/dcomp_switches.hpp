// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file dcomp_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/dcomp, declared from
///        dcomp_switches.def: `switches::dcomp::dcomp_diag.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::dcomp {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/dcomp/dcomp_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

}  // namespace vitreo::switches::dcomp
