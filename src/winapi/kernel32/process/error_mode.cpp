// SPDX-License-Identifier: LGPL-2.1-only

/// @file error_mode.cpp
/// @brief GetErrorMode, GetThreadErrorMode and SetThreadErrorMode.
///
/// The per-thread error mode and the queries of the process one. A thread
/// that never called SetThreadErrorMode reports the process error mode, which
/// SetErrorMode (kernel32_ext_helpers.cpp) owns.

#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/common/object_access.hpp"
#include "winapi/kernel32/filesystem/directory_changes.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/loader/module_internal.hpp"
#include "capsule/vfs/path_encoding.hpp"
#include "core/pe/parser/pe_parser.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/kernel32/console/console.hpp"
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
#include <span>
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

// -----------------------------------------------------------------------------
// Error mode (SetErrorMode / GetErrorMode / SetThreadErrorMode /
// GetThreadErrorMode)
//
// Windows keeps two error modes: a process-wide one owned by SetErrorMode and
// reported by GetErrorMode, and a per-thread one owned by SetThreadErrorMode
// and reported by GetThreadErrorMode. A thread that has never called
// SetThreadErrorMode reports the process error mode; once it has, its own mode
// takes precedence for that thread and the process mode is left untouched.
//
// Learn documents the settable per-thread bits as SEM_FAILCRITICALERRORS,
// SEM_NOGPFAULTERRORBOX and SEM_NOOPENFILEERRORBOX only.
// SEM_NOALIGNMENTFAULTEXCEPT is explicitly not settable per thread -- passing it
// (or any bit outside the documented set) fails with ERROR_INVALID_PARAMETER
// and leaves the thread error mode unchanged.
// -----------------------------------------------------------------------------
namespace {

constexpr u32 kSemFailCriticalErrors = 0x0001u;
constexpr u32 kSemNoGpFaultErrorBox  = 0x0002u;
constexpr u32 kSemNoOpenFileErrorBox = 0x8000u;
/// Bits SetThreadErrorMode accepts. SEM_NOALIGNMENTFAULTEXCEPT (0x0004) is
/// deliberately absent: it is a process-wide setting only.
constexpr u32 kThreadErrorModeValidBits =
    kSemFailCriticalErrors | kSemNoGpFaultErrorBox | kSemNoOpenFileErrorBox;

/// Per-thread override state. API handlers run on the calling guest thread's
/// host thread, so thread_local is the guest thread's storage.
thread_local bool t_thread_error_mode_set = false;
thread_local u32  t_thread_error_mode = 0;

} // namespace

u32 Kernel32ExtManager::current_thread_error_mode() const {
    return t_thread_error_mode_set ? t_thread_error_mode : m_error_mode;
}

void Kernel32ExtManager::impl_GetErrorMode(Marshaler& m) {
    // UINT GetErrorMode(void) -- the process error mode; never fails.
    m.set_return(m_error_mode);
}

void Kernel32ExtManager::impl_GetThreadErrorMode(Marshaler& m) {
    // DWORD GetThreadErrorMode(void) -- the calling thread's error mode; never
    // fails, and defaults to the process error mode.
    m.set_return(current_thread_error_mode());
}

void Kernel32ExtManager::impl_SetThreadErrorMode(Marshaler& m) {
    // BOOL SetThreadErrorMode(DWORD dwNewMode, LPDWORD lpOldMode)
    const u32 new_mode = static_cast<u32>(m.arg(0));
    const GuestAddr old_mode_ptr = m.arg_ptr(1);

    if ((new_mode & ~kThreadErrorModeValidBits) != 0u) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }

    const u32 old_mode = current_thread_error_mode();
    if (old_mode_ptr != 0) {
        // lpOldMode is _Out_opt_; when supplied it must be writable. A guest
        // that hands over unwritable memory gets a failure rather than
        // a silently dropped store.
        if (!m_memory.write_u32(old_mode_ptr, old_mode).is_ok()) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0u);
            return;
        }
    }

    t_thread_error_mode = new_mode;
    t_thread_error_mode_set = true;
    VITREO_TRACE("[kernel32_ext] SetThreadErrorMode(0x%x) -> old 0x%x\n",
                 new_mode, old_mode);
    m.set_return(1u);
}

} // namespace vitreo::winapi::kernel32
