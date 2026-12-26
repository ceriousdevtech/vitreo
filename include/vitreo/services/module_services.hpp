// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// Service group: module / DLL management

#pragma once

#include <vitreo/types.hpp>

namespace vitreo::winapi::inline ntdll {
class ModuleManager;
} // namespace vitreo::winapi::ntdll

namespace vitreo::winapi::inline msvcrt {
class CrtDataBlock;
} // namespace vitreo::winapi::msvcrt

namespace vitreo::winapi::inline kernel32 {
class Kernel32ExtManager;
} // namespace vitreo::winapi::kernel32

namespace vitreo {

struct ModuleServices {
    static constexpr u32 kServiceId = 3;

    winapi::ModuleManager&      module_mgr;
    winapi::Kernel32ExtManager& k32_ext_mgr;
    winapi::CrtDataBlock&       crt_data;
};

} // namespace vitreo
