// SPDX-License-Identifier: LGPL-2.1-only
//
// The gate tests are the VITREO_WS8=0 suite. Their tables come from
// create_media_foundation_modules(mgr, false), the call register_all_dlls
// makes with the kill switch set.
#pragma once

#include "winapi/media/mf_modules.hpp"

#include <gtest/gtest.h>

namespace vitreo::winapi::mftest {

/// @p dll's table with the kill switch set (an empty table, and a test
/// failure, when the kill switch registers no such module).
inline DllExports kill_switch_module(MfPlatManager& mgr, const std::string& dll) {
    for (auto& m : create_media_foundation_modules(mgr, false))
        if (m.dll == dll) return std::move(m.exports);
    ADD_FAILURE() << dll << " is not a kill-switch module";
    return {};
}

inline bool kill_switch_has_module(MfPlatManager& mgr, const std::string& dll) {
    for (const auto& m : create_media_foundation_modules(mgr, false))
        if (m.dll == dll) return true;
    return false;
}

}  // namespace vitreo::winapi::mftest
