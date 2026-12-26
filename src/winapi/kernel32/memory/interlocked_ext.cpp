// SPDX-License-Identifier: LGPL-2.1-only

/// @file interlocked_ext.cpp
/// @brief InterlockedExchangeAdd.
///
/// The InterlockedExchangeAdd export: an atomic add on a guest DWORD that
/// returns the previous value. Observed with CPU-Z.

#include "winapi/kernel32/kernel32_ext.hpp"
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

#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <filesystem>
#include <limits>
#include <random>
#include <sys/sysctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <libproc.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

void Kernel32ExtManager::impl_InterlockedExchangeAdd(Marshaler& m) {
    GuestAddr ptr = m.arg_ptr(0);
    u32 value = m.arg(1);

    u32 old_val = 0;
    if (auto* hp = m_memory.host_ptr_mut(ptr, 4)) {
        // Lock-free atomic add (returns previous value to match Win32 semantics).
        old_val = __atomic_fetch_add(reinterpret_cast<u32*>(hp), value, __ATOMIC_SEQ_CST);
    } else {
        auto old_r = m_memory.read_u32(ptr);
        old_val = old_r.is_ok() ? old_r.value() : 0;
        (void)m_memory.write_u32(ptr, old_val + value);
    }

    VITREO_TRACE("[k32ext] InterlockedExchangeAdd(*0x%llX, %u) -> %u\n",
                 static_cast<unsigned long long>(ptr), value, old_val);
    m.set_return(old_val);
}

} // namespace vitreo::winapi::kernel32
