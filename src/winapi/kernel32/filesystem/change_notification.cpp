// SPDX-License-Identifier: LGPL-2.1-only

/// @file change_notification.cpp
/// @brief FindFirstChangeNotificationA/W, FindNextChangeNotification, FindCloseChangeNotification.
///
/// Directory-change wait handles: a handle that becomes signalled when the
/// watched directory changes (DirectoryChangeService subscription), re-armed
/// by FindNextChangeNotification.

#include "winapi/kernel32/filesystem/file_path_internal.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/kernel32/filesystem/directory_changes.hpp"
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
#include "winapi/kernel32/process/vectored_exception.hpp"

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

void Kernel32ExtManager::impl_FindFirstChangeNotificationW(Marshaler& m) {
    // HANDLE FindFirstChangeNotificationW(LPCWSTR lpPathName,
    //   BOOL bWatchSubtree, DWORD dwNotifyFilter)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/
    // nf-fileapi-findfirstchangenotificationw
    const GuestAddr path_ptr = m.arg_ptr(0);
    const bool watch_subtree = m.arg(1) != 0;
    const u32 notify_filter = static_cast<u32>(m.arg(2));
    if (path_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(guest_file_handle(m.cpu_is_64bit(), INVALID_HANDLE));
        return;
    }
    const std::string path = m.read_wide_string(path_ptr).value_or("");
    const Handle event =
        start_change_notification(path, watch_subtree, notify_filter);
    if (event != INVALID_HANDLE && event != NULL_HANDLE) {
        ipc::ipc_log(
            "FindFirstChangeNotificationW path='%s' subtree=%d filter=0x%x "
            "-> h=0x%x",
            path.c_str(), watch_subtree ? 1 : 0, notify_filter,
            static_cast<unsigned>(event));
    } else {
        ipc::ipc_log(
            "FindFirstChangeNotificationW path='%s' subtree=%d filter=0x%x "
            "-> INVALID_HANDLE gle=0x%x",
            path.c_str(), watch_subtree ? 1 : 0, notify_filter,
            get_last_error());
    }
    m.set_return(guest_file_handle(m.cpu_is_64bit(), event));
}

void Kernel32ExtManager::impl_FindFirstChangeNotificationA(Marshaler& m) {
    // HANDLE FindFirstChangeNotificationA(LPCSTR, BOOL, DWORD)
    const GuestAddr path_ptr = m.arg_ptr(0);
    const bool watch_subtree = m.arg(1) != 0;
    const u32 notify_filter = static_cast<u32>(m.arg(2));
    if (path_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(guest_file_handle(m.cpu_is_64bit(), INVALID_HANDLE));
        return;
    }
    const std::string path = m.read_ansi_string(path_ptr).value_or("");
    const Handle event =
        start_change_notification(path, watch_subtree, notify_filter);
    if (event != INVALID_HANDLE) {
        ipc::ipc_log(
            "FindFirstChangeNotificationA path='%s' subtree=%d filter=0x%x "
            "-> h=0x%x",
            path.c_str(), watch_subtree ? 1 : 0, notify_filter,
            static_cast<unsigned>(event));
    }
    m.set_return(guest_file_handle(m.cpu_is_64bit(), event));
}

void Kernel32ExtManager::impl_FindNextChangeNotification(Marshaler& m) {
    // BOOL FindNextChangeNotification(HANDLE hChangeHandle)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/
    // nf-fileapi-findnextchangenotification
    const Handle handle = static_cast<Handle>(m.arg(0));
    bool known = false;
    {
        std::lock_guard lock(m_change_watch_mutex);
        known = m_change_watches.count(handle) != 0;
    }
    // A change recorded since the last signal satisfies the next wait.
    if (!known || !m_sync_manager || !directory_changes().rearm(handle)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_FindCloseChangeNotification(Marshaler& m) {
    // BOOL FindCloseChangeNotification(HANDLE hChangeHandle)
    // https://learn.microsoft.com/en-us/windows/win32/api/fileapi/
    // nf-fileapi-findclosechangenotification
    const Handle handle = static_cast<Handle>(m.arg(0));
    {
        std::lock_guard lock(m_change_watch_mutex);
        if (m_change_watches.erase(handle) == 0) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
    }
    // No signal reaches the handle once unsubscribe returns, so its value
    // can be recycled.
    directory_changes().unsubscribe(handle);
    if (m_sync_manager) (void)m_sync_manager->close_handle(handle);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
