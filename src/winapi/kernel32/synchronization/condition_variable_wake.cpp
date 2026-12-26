// SPDX-License-Identifier: LGPL-2.1-only

/// @file condition_variable_wake.cpp
/// @brief InitializeConditionVariable and WakeConditionVariable.
///
/// Kernel32ExtManager's CONDITION_VARIABLE initialiser and single-waiter wake,
/// over the guest-visible word that srw_word resolves.

#include "winapi/kernel32/filesystem/drive_type.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "ipc/hwnd_registry.hpp"
#include "ipc/process_handle.hpp"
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

void Kernel32ExtManager::impl_InitializeConditionVariable(Marshaler& m) {
    GuestAddr cv = m.arg_ptr(0);
    if (cv != 0) {
        // Zero pointer-sized field (CONDITION_VARIABLE = PVOID Ptr).
        (void)m.write_ptr(cv, 0);
    }
    VITREO_TRACE("[k32ext] InitializeConditionVariable(0x%llx)\n",
                 static_cast<unsigned long long>(cv));
}

void Kernel32ExtManager::impl_WakeConditionVariable(Marshaler& m) {
    GuestAddr cv = m.arg_ptr(0);
    {
        srw_word::Word cvw;
        if (srw_word::resolve(m_memory, m.arg_ptr(0), m.cpu_is_64bit(), cvw)) {
            srw_word::cv_wake(cvw, /*all=*/false);
            m.set_return(0);
            return;
        }
    }
    if (m_sync_manager != nullptr) {
        m_sync_manager->wake_condition_variable(cv);
    }
    // The native API is VOID.  Do not expose Vitreo's dispatch-gateway value
    // as an incidental pointer-sized return value.
    m.set_return(0);
    VITREO_TRACE("[k32ext] WakeConditionVariable(0x%llx)\n",
                 static_cast<unsigned long long>(cv));
}

} // namespace vitreo::winapi::kernel32
