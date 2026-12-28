#pragma once

/// @file nt_system_process_information.hpp
/// @brief NtQuerySystemInformation process, handle and per-processor classes
///        backed by Vitreo's process model.

#include <vitreo/common.hpp>
#include "ipc/process_registry.hpp"
#include "ipc/thread_registry.hpp"
#include "winapi/fwd.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace vitreo::winapi::inline ntdll {

/// One thread as the process classes list it (FILETIME units for times).
struct NtSystemThread {
    u32 thread_id = 0;
    u64 win32_start_address = 0;
    u64 creation_time = 0;
    u64 kernel_time = 0;
    u64 user_time = 0;
    i32 base_priority = 8;
    bool suspended = false;
};

/// One open handle of the current process, for the system handle lists.
struct NtSystemHandle {
    u64 value = 0;
    std::u16string type_name;
    u32 granted_access = 0;
    u32 attributes = 0;   ///< OBJ_INHERIT (2) / OBJ_PROTECT_CLOSE (1)
};

struct NtSystemProcessHost {
    /// The capsule's live guest processes (the current one included).
    std::function<std::vector<ipc::ProcessSnapshotEntry>()> processes;
    /// This process's Windows client ID.
    std::function<u32()> current_process_id;
    /// This process's live threads.
    std::function<std::vector<NtSystemThread>()> current_threads;
    /// Thread IDs of the capsule's other processes.
    std::function<std::vector<ipc::PeerThread>()> peer_threads;
    /// This process's open handles.
    std::function<std::vector<NtSystemHandle>()> current_handles;
    /// Win32 path -> NT device path, empty when no device names it.
    std::function<std::string(const std::string&)> nt_device_path;
    /// The SID every capsule process runs as (TokenUser).
    std::function<std::vector<u8>()> user_sid;
    /// GetSystemInfo().dwNumberOfProcessors for the caller.
    std::function<u32()> processor_count;
};

void set_nt_system_process_host(NtSystemProcessHost host);

/// One process as the process classes list it, for host code that answers
/// the same facts through another API (WMI's Win32_Process).
struct NtSystemProcess {
    u32 process_id = 0;
    u32 parent_process_id = 0;
    u32 session_id = 0;
    u32 host_pid = 0;             ///< 0 for the Idle process and System
    bool current = false;         ///< the calling process
    std::string image_name;       ///< UTF-8; empty for the Idle process
    std::string image_path;       ///< UTF-8 Win32 path; empty without an image
    u64 creation_time = 0;        ///< FILETIME, UTC
    u64 kernel_time = 0;
    u64 user_time = 0;
    u32 thread_count = 0;
    std::optional<u32> handle_count;  ///< known for the calling process
    i32 base_priority = 0;
    u32 page_faults = 0;
    u64 working_set = 0;          ///< bytes; no separate peak is kept
    u64 page_file_usage = 0;
    u64 peak_page_file_usage = 0;
};

/// The process list NtQuerySystemInformation reports, by process ID.
[[nodiscard]] std::vector<NtSystemProcess> list_system_processes();

/// SystemProcessInformation (5), SystemExtendedProcessInformation (57),
/// SystemFullProcessInformation (148).
void query_system_process_list(Marshaler& m, u32 info_class, GuestAddr buffer, u32 length,
                               GuestAddr return_length);

/// SystemHandleInformation (16), SystemExtendedHandleInformation (64).
void query_system_handle_list(Marshaler& m, u32 info_class, GuestAddr buffer, u32 length,
                              GuestAddr return_length);

/// SystemProcessorPerformanceInformation (8).
void query_system_processor_performance(Marshaler& m, GuestAddr buffer, u32 length,
                                        GuestAddr return_length);

} // namespace vitreo::winapi::ntdll
