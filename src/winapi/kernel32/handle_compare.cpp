// SPDX-License-Identifier: LGPL-2.1-only

/// @file handle_compare.cpp
/// @brief CompareObjectHandles.
///
/// Reports whether two handles refer to the same kernel object
/// (handleapi.h), failing with ERROR_NOT_SAME_OBJECT when they do not.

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

void Kernel32ExtManager::impl_CompareObjectHandles(Marshaler& m) {
    // BOOL CompareObjectHandles(HANDLE first, HANDLE second)
    // Learn (handleapi.h): TRUE when both refer to the same kernel object.
    const Handle first = static_cast<Handle>(m.arg(0));
    const Handle second = static_cast<Handle>(m.arg(1));
    if (m_handle_table == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (first == second && first != NULL_HANDLE) {
        // Same handle value always names the same object when valid, or for
        // NT pseudo-handles (-1/-2) which are process-scoped constants.
        if (first >= 0xFFFFFFFAu || m_handle_table->is_valid(first)) {
            m.set_return(1);
            return;
        }
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    // Pseudo-handle vs real process/thread: current-process (-1) matches a
    // Process handle whose pid is this host process.
    constexpr Handle kCurrentProcess = static_cast<Handle>(-1);
    constexpr Handle kCurrentThread = static_cast<Handle>(-2);
    auto same_process_pseudo = [&](Handle pseudo, Handle other) -> bool {
        if (pseudo != kCurrentProcess) return false;
        if (m_handle_table->get_type(other) != HandleType::Process) return false;
        auto* proc = static_cast<ipc::ProcessObject*>(
            m_handle_table->get(other, HandleType::Process));
        return proc != nullptr && proc->pid == ::getpid();
    };
    if (same_process_pseudo(first, second) ||
        same_process_pseudo(second, first)) {
        m.set_return(1);
        return;
    }
    if (first == kCurrentThread || second == kCurrentThread) {
        // Thread pseudo-handle equality with a real Thread handle is not
        // modeled yet (no current-thread object identity). A miss.
        set_last_error(error_codes::ERROR_NOT_SAME_OBJECT);
        m.set_return(0);
        return;
    }

    const HandleType t1 = m_handle_table->get_type(first);
    const HandleType t2 = m_handle_table->get_type(second);
    if (t1 == HandleType::Invalid || t2 == HandleType::Invalid) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (t1 != t2) {
        set_last_error(error_codes::ERROR_NOT_SAME_OBJECT);
        m.set_return(0);
        return;
    }
    void* o1 = m_handle_table->get(first, t1);
    void* o2 = m_handle_table->get(second, t2);
    if (o1 != nullptr && o1 == o2) {
        m.set_return(1);
        return;
    }
    set_last_error(error_codes::ERROR_NOT_SAME_OBJECT);
    m.set_return(0);
}

} // namespace vitreo::winapi::kernel32
