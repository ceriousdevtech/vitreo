// SPDX-License-Identifier: LGPL-2.1-only
#pragma once
/// @file crt_spawn.hpp
/// @brief The _exec* / _spawn* families and _cwait.

#include "winapi/core/thunk_registry.hpp"

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace vitreo::capsule { class Vfs; }

namespace vitreo::winapi::inline msvcrt {

class CrtMemoryManager;
class CrtEnvironmentManager;

/// How the spawn exports reach the rest of the process.
struct CrtSpawnServices {
    /// Address of a kernel32 export in the guest (0 when not loaded); the
    /// spawn exports call CreateProcessW, WaitForSingleObject,
    /// GetExitCodeProcess and CloseHandle through it, as the CRT does.
    std::function<GuestAddr(const char* name)> kernel32_export;
    /// The process environment in block order (NAME, value).
    std::function<std::vector<std::pair<std::string, std::string>>()> environment;
    /// This CRT's descriptor-inheritance block for STARTUPINFO
    /// cbReserved2/lpReserved2 (crt_stdio.hpp CrtInheritanceBlock): guest
    /// x64, include descriptors 0-2. nullopt is ENOMEM. Unset: no block.
    std::function<std::optional<std::vector<u8>>(bool x64, bool include_std)> inheritance_block;
};

DllExports create_crt_spawn_thunks(CrtMemoryManager& mem, CrtEnvironmentManager& env,
                                   capsule::Vfs& vfs, CrtSpawnServices services);

} // namespace vitreo::winapi::msvcrt
