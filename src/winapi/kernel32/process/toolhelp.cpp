// SPDX-License-Identifier: LGPL-2.1-only

/// @file toolhelp.cpp
/// @brief Toolhelp32 snapshots: CreateToolhelp32Snapshot, Process32First/Next, Thread32First/Next, Module32First/Next.
///
/// Snapshot creation and the ANSI and Unicode process and module iterators.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/heap/heap.hpp"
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
#include "ipc/hwnd_registry.hpp"
#include "ipc/thread_registry.hpp"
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

// =============================================================================
// Toolhelp32 Snapshot (observed with CPU-Z)
// =============================================================================

void Kernel32ExtManager::impl_CreateToolhelp32Snapshot(Marshaler& m) {
    const u32 flags = static_cast<u32>(m.arg(0));
    const u32 filter_pid = static_cast<u32>(m.arg(1)); // th32ProcessID

    u32 handle = ++m_toolhelp_handle;
    ToolhelpSnapshot snapshot;
    if ((flags & 0x2u) != 0 && m_process_snapshot_provider) {
        snapshot.processes = m_process_snapshot_provider();
    }
    if (snapshot.processes.empty()) {
        u32 pid = m_process_manager
            ? m_process_manager->get_current_process_id()
            : 1000u;
        std::string exe = "vitreo.exe";
        std::string image_path = exe;
        if (m_module_manager) {
            if (const auto* info = m_module_manager->get_module_info_by_handle(
                    m_module_manager->main_module_base())) {
                if (!info->name.empty()) {
                    exe = info->name;
                    image_path = info->name;
                }
            }
        }
        auto separator = exe.find_last_of("\\/");
        if (separator != std::string::npos) exe = exe.substr(separator + 1);
        snapshot.processes.push_back(
            {pid, 0, std::move(exe), std::move(image_path)});
    }
    // TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32. Tool Help snapshots are
    // immutable views: copy the module metadata now instead of consulting the
    // live loader table during Module32First/Next.
    const u32 self_pid = m_process_manager
        ? m_process_manager->get_current_process_id()
        : ipc::guest_process_id();
    if ((flags & 0x18u) != 0 &&
        (filter_pid == 0 || filter_pid == self_pid) &&
        m_module_manager != nullptr) {
        for (GuestAddr module_handle :
             m_module_manager->get_all_module_handles()) {
            const ModuleInfo* info =
                m_module_manager->get_module_info_by_handle(module_handle);
            if (info == nullptr || info->state != ModuleInfo::State::Loaded) {
                continue;
            }
            u64 image_size = 0;
            if (info->image_end > info->base_address) {
                image_size = info->image_end - info->base_address;
            } else if (info->synthetic_image) {
                image_size = info->synthetic_reported_size();
            }
            snapshot.modules.push_back({
                info->base_address,
                static_cast<u32>(std::min<u64>(
                    image_size, std::numeric_limits<u32>::max())),
                info->name,
                info->path,
            });
        }
    }
    // TH32CS_SNAPTHREAD lists every thread in the system; th32ProcessID is
    // ignored for it (Learn: CreateToolhelp32Snapshot; measured with a
    // thread walk filtered on th32OwnerProcessID, the way a caller finds
    // another process's threads). This process's threads come first, then
    // the capsule's other processes' (ipc/thread_registry.hpp).
    if ((flags & 0x4u) != 0) {
        if (m_thread_manager != nullptr) {
            snapshot.threads = m_thread_manager->list_thread_ids();
            snapshot.thread_owners.assign(snapshot.threads.size(), self_pid);
        }
        for (const ipc::PeerThread& peer : ipc::thread_registry_peers()) {
            snapshot.threads.push_back(peer.thread_id);
            snapshot.thread_owners.push_back(peer.process_id);
        }
    }
    // TH32CS_SNAPHEAPLIST: this process's heaps, the process heap first
    // (wine_staples_payload_probe heaplist_first: th32HeapID is
    // GetProcessHeap(), dwFlags HF32_DEFAULT; the others 0).
    if ((flags & 0x1u) != 0 && (filter_pid == 0 || filter_pid == self_pid) &&
        m_global_local_manager != nullptr) {
        snapshot.heaps = m_global_local_manager->heap_manager().heap_handles();
    }
    const usize count = snapshot.processes.size();
    const usize module_count = snapshot.modules.size();
    const usize thread_count = snapshot.threads.size();
    {
        std::lock_guard<std::mutex> snapshots(m_toolhelp_mutex);
        m_toolhelp_snapshots.insert_or_assign(handle, std::move(snapshot));
    }
    synthetic_handles::note_issued(static_cast<Handle>(handle));
    VITREO_TRACE(
        "[k32ext] CreateToolhelp32Snapshot(flags=0x%X pid=%u) -> 0x%X "
        "(%zu processes, %zu modules, %zu threads)\n",
        flags, filter_pid, handle, count, module_count, thread_count);
    m.set_return(handle);
}

void Kernel32ExtManager::impl_Process32First(Marshaler& m) {
    (void)write_next_process_entry(m, static_cast<u32>(m.arg(0)),
                                   m.arg_ptr(1), false, true);
}

void Kernel32ExtManager::impl_Process32Next(Marshaler& m) {
    (void)write_next_process_entry(m, static_cast<u32>(m.arg(0)),
                                   m.arg_ptr(1), false, false);
}

void Kernel32ExtManager::impl_Thread32First(Marshaler& m) {
    (void)write_next_thread_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), true);
}

void Kernel32ExtManager::impl_Thread32Next(Marshaler& m) {
    (void)write_next_thread_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), false);
}


void Kernel32ExtManager::impl_Module32First(Marshaler& m) {
    (void)write_next_module_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), false, true);
}

void Kernel32ExtManager::impl_Module32Next(Marshaler& m) {
    (void)write_next_module_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), false, false);
}

void Kernel32ExtManager::impl_Module32FirstW(Marshaler& m) {
    (void)write_next_module_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), true, true);
}
void Kernel32ExtManager::impl_Module32NextW(Marshaler& m) {
    (void)write_next_module_entry(m, static_cast<u32>(m.arg(0)),
                                  m.arg_ptr(1), true, false);
}

bool Kernel32ExtManager::write_next_module_entry(
    Marshaler& m, u32 snapshot, GuestAddr entry, bool wide, bool first) {
    // MODULEENTRY32 has native-width pointers and handles. On x64 the pointer
    // fields are aligned to 8 bytes, moving the string arrays from 32 to 48.
    constexpr u32 kMaxModuleName32 = 256;
    constexpr u32 kMaxPath = 260;
    const bool is_64bit = m.cpu_is_64bit();
    const u32 expected_size = wide
        ? (is_64bit ? 1080u : 1064u)
        : (is_64bit ? 568u : 548u);

    std::lock_guard<std::mutex> snapshots(m_toolhelp_mutex);
    auto found = m_toolhelp_snapshots.find(snapshot);
    if (found == m_toolhelp_snapshots.end()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return false;
    }
    if (entry == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }
    const u32 supplied_size = m.read_u32(entry).value_or(0);
    if (supplied_size < expected_size) {
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0);
        return false;
    }

    auto& state = found->second;
    if (first) state.next_module_index = 0;
    if (state.next_module_index >= state.modules.size()) {
        set_last_error(error_codes::ERROR_NO_MORE_FILES);
        m.set_return(0);
        return false;
    }

    const auto& module = state.modules[state.next_module_index++];
    const u32 process_id = m_process_manager
        ? m_process_manager->get_current_process_id()
        : ipc::guest_process_id();
    const u32 base_offset = is_64bit ? 24u : 20u;
    const u32 size_offset = is_64bit ? 32u : 24u;
    const u32 handle_offset = is_64bit ? 40u : 28u;
    const u32 name_offset = is_64bit ? 48u : 32u;
    const u32 path_offset = name_offset + kMaxModuleName32 * (wide ? 2u : 1u);

    (void)m.write_u32(entry + 4, 1);             // th32ModuleID
    (void)m.write_u32(entry + 8, process_id);    // th32ProcessID
    (void)m.write_u32(entry + 12, 0xFFFFu);      // GlblcntUsage
    (void)m.write_u32(entry + 16, 0xFFFFu);      // ProccntUsage
    if (is_64bit) {
        (void)m.write_u64(entry + base_offset, module.base_address);
        (void)m.write_u64(entry + handle_offset, module.base_address);
    } else {
        (void)m.write_u32(entry + base_offset,
                          static_cast<u32>(module.base_address));
        (void)m.write_u32(entry + handle_offset,
                          static_cast<u32>(module.base_address));
    }
    (void)m.write_u32(entry + size_offset, module.image_size);

    auto write_string = [&](GuestAddr destination, u32 capacity,
                            std::string_view value) {
        if (wide) {
            const auto utf16 = utf8_to_utf16(value);
            const usize count = std::min<usize>(utf16.size(), capacity - 1);
            for (usize i = 0; i < count; ++i) {
                (void)m.write_u16(destination + i * 2, utf16[i]);
            }
            (void)m.write_u16(destination + count * 2, 0);
        } else {
            const usize count = std::min<usize>(value.size(), capacity - 1);
            for (usize i = 0; i < count; ++i) {
                (void)m.write_u8(destination + i,
                                 static_cast<u8>(value[i]));
            }
            (void)m.write_u8(destination + count, 0);
        }
    };
    write_string(entry + name_offset, kMaxModuleName32, module.name);
    write_string(entry + path_offset, kMaxPath, module.path);

    VITREO_TRACE(
        "[k32ext] Module32%s -> pid=%u base=0x%llX size=%u name='%s'\n",
        wide ? "W" : "A", process_id,
        static_cast<unsigned long long>(module.base_address),
        module.image_size, module.name.c_str());
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
    return true;
}
namespace {
constexpr u32 kPe32MaxPath = 260;

struct ProcessEntryLayout {
    u32 required_size;
    u32 default_heap_offset;
    u32 module_id_offset;
    u32 thread_count_offset;
    u32 parent_pid_offset;
    u32 priority_offset;
    u32 flags_offset;
    u32 name_offset;
};

[[nodiscard]] ProcessEntryLayout process_entry_layout(bool is_64bit,
                                                       bool wide) {
    if (is_64bit) {
        // ULONG_PTR is 8-byte aligned. The structure itself is rounded to its
        // 8-byte native alignment after the fixed-size filename array.
        return {
            wide ? 568u : 304u, 16u, 24u, 28u, 32u, 36u, 40u, 44u};
    }
    return {
        wide ? 556u : 296u, 12u, 16u, 20u, 24u, 28u, 32u, 36u};
}
} // namespace

void Kernel32ExtManager::write_process_entry(
    Marshaler& m, GuestAddr entry, bool wide,
    const ipc::ProcessSnapshotEntry& process) {
    const ProcessEntryLayout layout =
        process_entry_layout(m.cpu_is_64bit(), wide);
    (void)m.write_u32(entry + 0, layout.required_size); // dwSize
    (void)m.write_u32(entry + 4, 0);      // cntUsage (obsolete)
    (void)m.write_u32(entry + 8, process.pid); // th32ProcessID
    if (m.cpu_is_64bit()) {
        (void)m.write_u64(entry + layout.default_heap_offset, 0);
    } else {
        (void)m.write_u32(entry + layout.default_heap_offset, 0);
    }
    (void)m.write_u32(entry + layout.module_id_offset, 0);
    (void)m.write_u32(entry + layout.thread_count_offset, 1);
    (void)m.write_u32(entry + layout.parent_pid_offset, process.parent_pid);
    (void)m.write_u32(entry + layout.priority_offset, 8);
    (void)m.write_u32(entry + layout.flags_offset, 0);

    const usize n = std::min<usize>(process.image_name.size(), kPe32MaxPath - 1);
    for (usize i = 0; i < n; ++i) {
        const auto c = static_cast<u8>(process.image_name[i]);
        if (wide) {
            (void)m.write_u16(entry + layout.name_offset + i * 2, c);
        } else {
            (void)m.write_u8(entry + layout.name_offset + i, c);
        }
    }
    if (wide) {
        (void)m.write_u16(entry + layout.name_offset + n * 2, 0);
    } else {
        (void)m.write_u8(entry + layout.name_offset + n, 0);
    }

    VITREO_TRACE(
        "[k32ext] Process32%s(size=%u native=%u) -> pid=%u parent=%u "
        "exe='%s'\n",
        wide ? "W" : "A", layout.required_size, layout.required_size,
        process.pid, process.parent_pid, process.image_name.c_str());
}

bool Kernel32ExtManager::write_next_process_entry(
    Marshaler& m, u32 snapshot, GuestAddr entry, bool wide, bool first) {
    std::lock_guard<std::mutex> snapshots(m_toolhelp_mutex);
    auto found = m_toolhelp_snapshots.find(snapshot);
    if (entry == 0 || found == m_toolhelp_snapshots.end()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }

    const ProcessEntryLayout layout =
        process_entry_layout(m.cpu_is_64bit(), wide);
    const auto input_size = m.read_u32(entry);
    if (input_size.is_err() || input_size.value() < layout.required_size) {
        VITREO_TRACE(
            "[k32ext] Process32%s rejected dwSize=%u required=%u\n",
            wide ? "W" : "A", input_size.value_or(0),
            layout.required_size);
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0);
        return false;
    }
    VITREO_TRACE("[k32ext] Process32%s accepted dwSize=%u required=%u\n",
                 wide ? "W" : "A", input_size.value(),
                 layout.required_size);

    auto& state = found->second;
    if (first) state.next_index = 0;
    if (state.next_index >= state.processes.size()) {
        set_last_error(error_codes::ERROR_NO_MORE_FILES);
        m.set_return(0);
        return false;
    }

    write_process_entry(m, entry, wide, state.processes[state.next_index++]);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
    return true;
}

bool Kernel32ExtManager::write_next_thread_entry(
    Marshaler& m, u32 snapshot, GuestAddr entry, bool first) {
    // BOOL Thread32First/Next(HANDLE, LPTHREADENTRY32)
    // https://learn.microsoft.com/en-us/windows/win32/api/tlhelp32/nf-tlhelp32-thread32first
    std::lock_guard<std::mutex> snapshots(m_toolhelp_mutex);
    auto found = m_toolhelp_snapshots.find(snapshot);
    if (entry == 0 || found == m_toolhelp_snapshots.end()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return false;
    }

    auto& state = found->second;
    if (first) state.next_thread_index = 0;
    if (state.next_thread_index >= state.threads.size()) {
        set_last_error(error_codes::ERROR_NO_MORE_FILES);
        m.set_return(0);
        return false;
    }

    const usize index = state.next_thread_index++;
    const u32 tid = state.threads[index];
    const u32 owner_pid = index < state.thread_owners.size()
        ? state.thread_owners[index]
        : (m_process_manager ? m_process_manager->get_current_process_id() : 0);
    // THREADENTRY32: dwSize must be at least 28 on input.
    const u32 dw_size = m.read_u32(entry).value_or(0);
    if (dw_size < 28) {
        set_last_error(error_codes::ERROR_BAD_LENGTH);
        m.set_return(0);
        return false;
    }
    (void)m.write_u32(entry + 0, 28);          // dwSize
    (void)m.write_u32(entry + 4, 1);           // cntUsage
    (void)m.write_u32(entry + 8, tid);         // th32ThreadID
    (void)m.write_u32(entry + 12, owner_pid);  // th32OwnerProcessID
    (void)m.write_u32(entry + 16, 8);          // tpBasePri (THREAD_PRIORITY_NORMAL)
    (void)m.write_u32(entry + 20, 0);          // tpDeltaPri
    (void)m.write_u32(entry + 24, 0);          // dwFlags
    VITREO_TRACE("[k32ext] Thread32 -> tid=%u owner=%u\n", tid, owner_pid);
    set_last_error(error_codes::ERROR_SUCCESS);
    m.set_return(1);
    return true;
}

void Kernel32ExtManager::impl_Process32FirstW(Marshaler& m) {
    (void)write_next_process_entry(m, static_cast<u32>(m.arg(0)),
                                   m.arg_ptr(1), true, true);
}

void Kernel32ExtManager::impl_Process32NextW(Marshaler& m) {
    (void)write_next_process_entry(m, static_cast<u32>(m.arg(0)),
                                   m.arg_ptr(1), true, false);
}

} // namespace vitreo::winapi::kernel32

namespace vitreo::winapi::inline kernel32 {

// BOOL Heap32ListFirst(HANDLE hSnapshot, LPHEAPLIST32 lphl)
// BOOL Heap32ListNext(HANDLE hSnapshot, LPHEAPLIST32 lphl)
// HEAPLIST32 { SIZE_T dwSize; DWORD th32ProcessID; ULONG_PTR th32HeapID;
// DWORD dwFlags; } (tlhelp32.h): 16 bytes on x86, 32 on x64. Measured on
// Windows 11 (wine_staples_payload_probe "-- kernel32", x86 and x64): dwSize
// other than sizeof(HEAPLIST32) -> ERROR_BAD_LENGTH; a handle that is not a
// snapshot -> ERROR_INVALID_HANDLE; a snapshot without heaps or past its
// last heap -> ERROR_NO_MORE_FILES; the process heap comes first with
// HF32_DEFAULT (1). Success leaves the last error.
void Kernel32ExtManager::write_heap_list_entry(Marshaler& m, bool first) {
    const bool x64 = m.cpu_is_64bit();
    const u32 size = x64 ? 32u : 16u;
    const u32 snapshot = static_cast<u32>(m.arg(0));
    const GuestAddr entry = m.arg_ptr(1);
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    std::lock_guard<std::mutex> snapshots(m_toolhelp_mutex);
    auto found = m_toolhelp_snapshots.find(snapshot);
    if (found == m_toolhelp_snapshots.end()) return fail(error_codes::ERROR_INVALID_HANDLE);
    auto supplied = m.read_ptr(entry);
    if (entry == 0 || supplied.is_err()) return fail(error_codes::ERROR_NOACCESS);
    if (supplied.value() != size) return fail(error_codes::ERROR_BAD_LENGTH);
    auto& state = found->second;
    if (first) state.next_heap_index = 0;
    if (state.next_heap_index >= state.heaps.size()) return fail(error_codes::ERROR_NO_MORE_FILES);
    const usize index = state.next_heap_index++;
    const u32 pid = m_process_manager ? m_process_manager->get_current_process_id() : ipc::guest_process_id();
    (void)m.write_u32(entry + (x64 ? 8 : 4), pid);
    (void)m.write_ptr(entry + (x64 ? 16 : 8), state.heaps[index]);
    (void)m.write_u32(entry + (x64 ? 24 : 12), index == 0 ? 1u : 0u);  // HF32_DEFAULT
    m.set_return(1);
}

void Kernel32ExtManager::impl_Heap32ListFirst(Marshaler& m) { write_heap_list_entry(m, true); }
void Kernel32ExtManager::impl_Heap32ListNext(Marshaler& m) { write_heap_list_entry(m, false); }

}  // namespace vitreo::winapi::kernel32
