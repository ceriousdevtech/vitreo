// SPDX-License-Identifier: LGPL-2.1-only

/// @file directory_change_watch.cpp
/// @brief ReadDirectoryChangesW and the FindFirstChangeNotification watch machinery.
///
/// ReadDirectoryChangesW over the shared DirectoryChangeService
/// (directory_changes, on_directory_watch_close), and the FindFirstChangeNotification
/// handles subscribed to the same service (start_change_notification,
/// stop_all_change_notification_watches).
/// A file-management contract; it lives in process/ only because the file it
/// was cut from did.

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
#include <unordered_set>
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

DirectoryChangeService& Kernel32ExtManager::directory_changes() {
    std::call_once(m_directory_changes_once, [this] {
        DirectoryChangeService::Completion completion;
        completion.overlapped = [this](u32 handle, u32 bytes, GuestAddr overlapped,
                                       bool is_64bit, u32 nt_status, u32 win_error) {
            complete_overlapped_file_io(handle, bytes, overlapped, is_64bit, nt_status,
                                        win_error, false);
        };
        completion.routine = [this](u32 thread_id, GuestAddr routine, u32 win_error,
                                    u32 bytes, GuestAddr overlapped) {
            if (m_thread_manager) {
                (void)m_thread_manager->queue_apc3_for_thread(thread_id, routine, win_error,
                                                              bytes, overlapped);
            }
        };
        m_directory_changes =
            std::make_shared<DirectoryChangeService>(m_memory, std::move(completion));
    });
    return *m_directory_changes;
}

void Kernel32ExtManager::on_directory_watch_close(Handle handle) {
    if (m_directory_changes) m_directory_changes->close(handle);
}

void Kernel32ExtManager::impl_ReadDirectoryChangesW(Marshaler& m) {
    // BOOL ReadDirectoryChangesW(HANDLE hDirectory, LPVOID lpBuffer,
    //     DWORD nBufferLength, BOOL bWatchSubtree, DWORD dwNotifyFilter,
    //     LPDWORD lpBytesReturned, LPOVERLAPPED lpOverlapped,
    //     LPOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine)
    // Errors measured by tools/oracle_probe/read_dir_changes_probe (x86 = x64).
    const Handle handle = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 length = static_cast<u32>(m.arg(2));
    const bool subtree = static_cast<u32>(m.arg(3)) != 0;
    const u32 filter = static_cast<u32>(m.arg(4));
    const GuestAddr bytes_out = m.arg_ptr(5);
    const GuestAddr overlapped = m.arg_ptr(6);
    const GuestAddr routine = m.arg_ptr(7);
    const auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0u);
    };
    if (m_handle_table == nullptr || m_file_manager == nullptr || handle == NULL_HANDLE ||
        handle == INVALID_HANDLE || m_handle_table->get_type(handle) == HandleType::Invalid) {
        return fail(error_codes::ERROR_INVALID_HANDLE);
    }
    if (filter == 0 || (filter & ~dirchange::kValidFilter) != 0) {
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    // A directory opened through CreateFile (FILE_FLAG_BACKUP_SEMANTICS).
    std::string host_directory;
    if (m_handle_table->get_type(handle) == HandleType::File) {
        const std::string guest = m_file_manager->path_for_handle(handle);
        if (!guest.empty()) {
            auto host = m_vfs.resolve_host_path(guest);
            std::error_code ec;
            if (host.is_ok() && std::filesystem::is_directory(host.value(), ec)) {
                host_directory = host.value();
            }
        }
    }
    if (host_directory.empty()) return fail(error_codes::ERROR_INVALID_PARAMETER);
    constexpr u32 FILE_LIST_DIRECTORY = 0x0001;
    const u32 granted =
        object_access::file_granted_access(m_handle_table->get_access(handle), HandleAccess::All);
    if ((granted & FILE_LIST_DIRECTORY) == 0) return fail(error_codes::ERROR_ACCESS_DENIED);
    if (length != 0 && (buffer == 0 || !m_memory.guest_can_write(buffer, length))) {
        return fail(error_codes::ERROR_NOACCESS);
    }

    DirectoryChangeService::Request request;
    request.handle = handle;
    request.host_directory = host_directory;
    request.buffer = buffer;
    request.length = length;
    request.subtree = subtree;
    request.filter = filter;
    request.overlapped = overlapped;
    request.routine = routine;
    request.thread_id = ThreadManager::get_current_thread_id_static();
    request.pending_mark = io_pending_for_current_thread();
    request.is_64bit = m.cpu_is_64bit();

    if (overlapped != 0 && m_file_manager->is_overlapped_file(handle)) {
        constexpr u32 STATUS_PENDING = 0x00000103;
        const GuestAddr event_field = overlapped + (request.is_64bit ? 24u : 16u);
        const u64 event = request.is_64bit ? m_memory.read_u64(event_field).value_or(0)
                                           : m_memory.read_u32(event_field).value_or(0);
        if (event != 0 && m_sync_manager) {
            (void)m_sync_manager->reset_event(static_cast<Handle>(event & ~u64{1}));
        }
        (void)(request.is_64bit ? m_memory.write_u64(overlapped, STATUS_PENDING)
                                : m_memory.write_u32(overlapped, STATUS_PENDING));
        if (!directory_changes().start(request)) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!ReadDirectoryChangesW: "
                                     "host change notifications unavailable\n");
            });
            return fail(error_codes::ERROR_NOT_SUPPORTED);
        }
        // Measured: the overlapped form returns TRUE once queued.
        m.set_return(1u);
        return;
    }

    // Synchronous: the call blocks until changes arrive (measured).
    u32 bytes = 0;
    const u32 status = directory_changes().wait(request, bytes);
    if (status == 0xC0000001u) return fail(error_codes::ERROR_NOT_SUPPORTED);
    if (bytes_out != 0) (void)m_memory.write_u32(bytes_out, bytes);
    if (overlapped != 0) {
        // A non-overlapped handle with an OVERLAPPED completes synchronously
        // and still reports through it.
        complete_overlapped_file_io(handle, bytes, overlapped, request.is_64bit, status,
                                    status == 0 ? 0 : dirchange::ERROR_NOTIFY_ENUM_DIR, true);
    }
    if (status == dirchange::STATUS_NOTIFY_CLEANUP) return fail(dirchange::ERROR_NOTIFY_CLEANUP);
    set_last_error(status == 0 ? error_codes::ERROR_SUCCESS : dirchange::ERROR_NOTIFY_ENUM_DIR);
    m.set_return(1u);
}

namespace {

// Microsoft Learn (FindFirstChangeNotificationW): path must be a full path to
// an existing directory -- not relative and not empty.
[[nodiscard]] bool is_absolute_windows_directory_path(
    std::string_view path) noexcept {
    if (path.empty()) return false;
    if (path.size() >= 3 &&
        std::isalpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    return path.size() >= 2 && path[0] == '\\' && path[1] == '\\';
}

}  // namespace

void Kernel32ExtManager::stop_all_change_notification_watches() {
    std::unordered_set<Handle> handles;
    {
        std::lock_guard lock(m_change_watch_mutex);
        handles.swap(m_change_watches);
    }
    for (const Handle handle : handles) {
        if (m_directory_changes) m_directory_changes->unsubscribe(handle);
        if (m_sync_manager) (void)m_sync_manager->close_handle(handle);
    }
}

Handle Kernel32ExtManager::start_change_notification(const std::string& path,
                                                     bool watch_subtree,
                                                     u32 notify_filter) {
    if (!m_sync_manager) {
        set_last_error(error_codes::ERROR_INVALID_FUNCTION);
        return INVALID_HANDLE;
    }
    if (!is_absolute_windows_directory_path(path)) {
        set_last_error(error_codes::ERROR_INVALID_NAME);
        return INVALID_HANDLE;
    }
    if (notify_filter == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        return INVALID_HANDLE;
    }

    u32 attrs = INVALID_FILE_ATTRIBUTES;
    if (m_file_search_manager) {
        attrs = m_file_search_manager->get_file_attributes(path);
    } else {
        auto info = m_vfs.stat(path);
        if (info.is_ok()) {
            attrs = static_cast<u32>(info.value().attributes);
        } else {
            set_last_error(error_codes::ERROR_FILE_NOT_FOUND);
        }
    }
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return INVALID_HANDLE;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        set_last_error(error_codes::ERROR_DIRECTORY);
        return INVALID_HANDLE;
    }

    auto host = m_vfs.resolve_host_path(path);
    if (host.is_err()) {
        set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
        return INVALID_HANDLE;
    }

    // The notification object is an internal event; CreateEvent's success
    // code must not leak: FindFirstChangeNotification leaves the last error
    // untouched on success (measured on Windows 11:
    // last_error_on_success_probe.expected).
    const u32 entry_error = get_last_error();
    const Handle event =
        m_sync_manager->create_event(/*manual_reset=*/false,
                                     /*initial_state=*/false, "");
    if (event == NULL_HANDLE || event == INVALID_HANDLE) {
        set_last_error(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        return INVALID_HANDLE;
    }

    // Runs on the host event queue; unsubscribe waits it out, so it never
    // outlives the handle.
    const bool subscribed = directory_changes().subscribe(
        event, host.value(), watch_subtree, notify_filter, [this, event](bool signalled) {
            if (signalled) {
                (void)m_sync_manager->set_event(event);
            } else {
                (void)m_sync_manager->reset_event(event);
            }
        });
    if (!subscribed) {
        (void)m_sync_manager->close_handle(event);
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!FindFirstChangeNotification: "
                                 "host change notifications unavailable\n");
        });
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        return INVALID_HANDLE;
    }
    {
        std::lock_guard lock(m_change_watch_mutex);
        m_change_watches.insert(event);
    }
    set_last_error(entry_error);
    return event;
}

} // namespace vitreo::winapi::kernel32
