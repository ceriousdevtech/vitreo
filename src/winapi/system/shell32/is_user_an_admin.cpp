// SPDX-License-Identifier: LGPL-2.1-only

/// @file is_user_an_admin.cpp
/// @brief shell32.dll IsUserAnAdmin (ordinal 680): the capsule elevation state.

#include "shell_paths.hpp"
#include "winapi/system/shell32/shell_paths_internal.hpp"
#include "winapi/common/elevation.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/com/ole32/task_memory.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/host_filesystem.hpp"
#include "winapi/ui/comctl32/comctl32.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "core/memory/guest_memory.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <cstdio>
#include <spawn.h>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/wait.h>

namespace vitreo::winapi::inline shell32 {

u32 ShellPathManager::is_user_an_admin() const {
    const bool elevated =
        m_elevation != nullptr && m_elevation->is_elevated();
    VITREO_TRACE("[shell32] IsUserAnAdmin (ordinal 680): returning %s\n",
                 elevated ? "TRUE" : "FALSE");
    return elevated ? 1u : 0u;
}

} // namespace vitreo::winapi::shell32
