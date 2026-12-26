// SPDX-License-Identifier: LGPL-2.1-only
#pragma once

#include <vitreo/common.hpp>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

struct LoadedModuleSnapshot {
    GuestAddr base{0};
    u32 size{0};
    GuestAddr entry{0};
    std::string path;
};

struct ProcessModuleSnapshot {
    bool is_64bit{false};
    std::vector<LoadedModuleSnapshot> modules;
};

} // namespace vitreo::winapi::ntdll
