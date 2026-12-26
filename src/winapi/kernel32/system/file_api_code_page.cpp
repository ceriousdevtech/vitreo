// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_api_code_page.cpp
/// @brief AreFileApisANSI, SetFileApisToANSI and SetFileApisToOEM.
///
/// The process flag that says whether the ANSI file APIs translate names
/// through the ANSI or the OEM code page. The MSVC CRT looks these up at
/// startup.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "vitreo/filetime.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/sync/srw_word.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/thread/thread_suspend.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/process_handle.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "ipc/process_session.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "core/pe/parser/manifest_info.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::impl_AreFileApisANSI(Marshaler& m) {
    // BOOL AreFileApisANSI(void)
    // TRUE while the ANSI file APIs translate through the ANSI code page,
    // FALSE after SetFileApisToOEM. ANSI is the process default.
    m.set_return(m_file_apis_ansi.load(std::memory_order_relaxed) ? 1u : 0u);
}

void Kernel32ExtManager::impl_SetFileApisToANSI(Marshaler& m) {
    // void SetFileApisToANSI(void)
    m_file_apis_ansi.store(true, std::memory_order_relaxed);
    m.set_return(0);
}

void Kernel32ExtManager::impl_SetFileApisToOEM(Marshaler& m) {
    // void SetFileApisToOEM(void)
    //
    // The flag is recorded so AreFileApisANSI answers truthfully; the
    // translation itself is unaffected because Vitreo's ANSI<->UTF-16 path
    // already maps CP_OEMCP onto the same CP-1252 table as CP_ACP (see
    // locale/string_conv.cpp). A guest that flips to OEM and reads the flag
    // back must not be told it is still in ANSI mode.
    m_file_apis_ansi.store(false, std::memory_order_relaxed);
    m.set_return(0);
}

} // namespace vitreo::winapi::kernel32
