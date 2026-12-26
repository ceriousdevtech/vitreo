// SPDX-License-Identifier: LGPL-2.1-only
/// @file process_registry.hpp
/// @brief Capsule-scoped discovery of live Vitreo guest processes.

#pragma once

#include <vitreo/common.hpp>

#include <string>
#include <optional>
#include <vector>

namespace vitreo::ipc {

struct ProcessSnapshotEntry {
    /// Windows client ID (multiple of 4). Toolhelp, OpenProcess, and
    /// EnumProcesses publish this, never the host pid.
    u32 pid{0};
    /// Windows client ID of the parent, or 0 when this process has none.
    u32 parent_pid{0};
    std::string image_name;
    std::string image_path;
    u32 primary_thread_id{0};
    /// macOS pid of the Vitreo process that hosts this guest. Liveness,
    /// signals, and cross-process IPC use this. Guest APIs do not.
    u32 host_pid{0};
};

/// Publish one guest process in its capsule for the lifetime of this object.
class ProcessRegistration {
public:
    ProcessRegistration(const std::string& capsule_root,
                        const std::string& image_name,
                        const std::string& image_path = {},
                        u32 primary_thread_id = 0,
                        u32 guest_pid = 0,
                        u32 guest_parent_pid = 0);
    ~ProcessRegistration();

    ProcessRegistration(const ProcessRegistration&) = delete;
    ProcessRegistration& operator=(const ProcessRegistration&) = delete;
    ProcessRegistration(ProcessRegistration&& other) noexcept;
    ProcessRegistration& operator=(ProcessRegistration&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return !m_path.empty(); }

private:
    std::string m_path;
};

/// Publish a child this process just created, before it has started and
/// registered itself: Windows can open a process by ID as soon as CreateProcess
/// returns (CREATE_SUSPENDED included), so another process given the child's
/// ID must find it. The child's own registration replaces the record; a
/// record that is already there is left alone.
void publish_child_process(const std::string& capsule_root, u32 child_host_pid,
                           const std::string& image_name, const std::string& image_path,
                           u32 primary_thread_id, u32 guest_pid);

/// Capture the live guest processes currently registered in one capsule.
[[nodiscard]] std::vector<ProcessSnapshotEntry> list_processes(
    const std::string& capsule_root);

/// Resolve a published primary TID to the host pid of its owner.
[[nodiscard]] std::optional<u32> primary_thread_owner(u32 thread_id);

/// Creation time of host process @p host_pid as a Windows FILETIME (100 ns
/// units since 1601), from the kernel's recorded start instant, so every
/// reader (GetProcessTimes, RM_UNIQUE_PROCESS) gets the same exact value.
/// nullopt when the process is gone.
[[nodiscard]] std::optional<u64> host_process_start_filetime(u32 host_pid);

/// Windows client ID for a host pid, or 0 when this capsule has not
/// published one. The current process maps through guest_process_id().
[[nodiscard]] u32 windows_process_id_for_host(u32 host_pid);

} // namespace vitreo::ipc
