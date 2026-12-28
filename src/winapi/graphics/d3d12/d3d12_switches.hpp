// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

/// @file d3d12_switches.hpp
/// @brief The runtime switches of src/winapi/graphics/d3d12, declared from
///        d3d12_switches.def: `switches::d3d12::d3d12_direct.enabled()`.

#include <vitreo/switch.hpp>

namespace vitreo::switches::d3d12 {

#define VITREO_SWITCH VITREO_SWITCH_DECLARE
#define VITREO_SWITCH_VIEW VITREO_SWITCH_DECLARE
#include "winapi/graphics/d3d12/d3d12_switches.def"
#undef VITREO_SWITCH
#undef VITREO_SWITCH_VIEW

[[nodiscard]] inline bool use_cull_index(bool instanced) noexcept {
    const char* override = d3d12_cull_index.c_str();
    if (override == nullptr) return !instanced;
    return !(override[0] == '0' && override[1] == '\0');
}

inline constexpr u32 kAutomaticCullPeerCorners = 1536;

[[nodiscard]] inline bool use_cull_peers(u32 corners, bool direct_indexed) noexcept {
    const char* override = d3d12_vertex_cull_share_peers.c_str();
    if (override != nullptr) return override[0] != '0';
    return direct_indexed && corners >= kAutomaticCullPeerCorners && corners % 3u == 0u;
}

[[nodiscard]] inline bool use_native_instance_cull() noexcept {
    const char* override = d3d12_native_instance_cull.c_str();
    return override == nullptr || !(override[0] == '0' && override[1] == '\0');
}

}  // namespace vitreo::switches::d3d12
