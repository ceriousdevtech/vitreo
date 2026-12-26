// SPDX-License-Identifier: LGPL-2.1-only

/// @file proc_thread_attribute_list.cpp
/// @brief InitializeProcThreadAttributeList, UpdateProcThreadAttribute and DeleteProcThreadAttributeList.
///
/// The PROC_THREAD_ATTRIBUTE_LIST a caller builds for CreateProcess with
/// EXTENDED_STARTUPINFO_PRESENT: sizing and initialising the list, recording
/// each attribute, and releasing it.

#include "ipc/process_registry.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/thread_context.hpp"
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
#include "winapi/common/thread_times_oracle.hpp"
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

void Kernel32ExtManager::impl_InitializeProcThreadAttributeList(Marshaler& m) {
    GuestAddr list = m.arg_ptr(0);
    const u32 attribute_capacity = static_cast<u32>(m.arg(1));
    const u32 flags = static_cast<u32>(m.arg(2));
    GuestAddr size_ptr = m.arg_ptr(3);
    // tools/oracle_probe/proc_thread_attribute_count_probe (x86 and x64):
    // 0..37 attributes are valid (a count-0 list is what CPython sizes for a
    // startupinfo without a handle_list), 38 and up or any flag is
    // ERROR_INVALID_PARAMETER.
    if (size_ptr == 0 || flags != 0 || attribute_capacity > 37) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // The structure is opaque to callers. Reserve a fixed header plus one
    // pointer-sized key/size/value record per requested attribute.
    // The measured sizes: 24 + 24 per attribute on x64, 20 + 12 on x86.
    const u64 pointer_size = m.cpu_is_64bit() ? 8u : 4u;
    const u64 required_size = (m.cpu_is_64bit() ? 24u : 20u) +
        static_cast<u64>(attribute_capacity) * pointer_size * 3u;
    auto write_required_size = [&] {
        if (m.cpu_is_64bit()) {
            return m_memory.write_u64(size_ptr, required_size).is_ok();
        }
        return m_memory
            .write_u32(size_ptr, static_cast<u32>(required_size))
            .is_ok();
    };

    if (list == 0) {
        if (!write_required_size()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    u64 supplied_size = 0;
    if (m.cpu_is_64bit()) {
        auto value = m_memory.read_u64(size_ptr);
        if (value.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        supplied_size = value.value();
    } else {
        auto value = m_memory.read_u32(size_ptr);
        if (value.is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        supplied_size = value.value();
    }
    if (!write_required_size()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (supplied_size < required_size) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(0);
        return;
    }

    for (u64 index = 0; index < required_size; ++index) {
        if (m_memory.write_u8(list + index, 0).is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
        ProcThreadAttributeListState state;
        state.capacity = attribute_capacity;
        m_proc_thread_attribute_lists[list] = std::move(state);
    }
    ipc::ipc_log(
        "InitializeProcThreadAttributeList list=0x%llx capacity=%u size=%llu -> TRUE",
        static_cast<unsigned long long>(list), attribute_capacity,
        static_cast<unsigned long long>(required_size));
    VITREO_TRACE(
        "[kernel32_ext] InitializeProcThreadAttributeList(list=0x%llx, "
        "capacity=%u, size=%llu) -> TRUE\n",
        static_cast<unsigned long long>(list), attribute_capacity,
        static_cast<unsigned long long>(required_size));
    m.set_return(1);
}

void Kernel32ExtManager::impl_UpdateProcThreadAttribute(Marshaler& m) {
    constexpr u64 PROC_THREAD_ATTRIBUTE_HANDLE_LIST = 0x00020002;
    constexpr u64 PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY = 0x00020007;
    constexpr u64 PROC_THREAD_ATTRIBUTE_JOB_LIST = 0x0002000D;
    constexpr u64 PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY = 0x0002000E;
    constexpr u64 PROC_THREAD_ATTRIBUTE_COMPONENT_FILTER = 0x0002001A;
    constexpr u64 PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE = 0x00020016;
    constexpr u32 PROCESS_CREATION_CHILD_PROCESS_RESTRICTED = 0x1;
    constexpr u32 PROCESS_CREATION_CHILD_PROCESS_OVERRIDE = 0x2;
    const GuestAddr list = m.arg_ptr(0);
    const u64 flags = m.arg(1);
    const u64 attribute = m.arg(2);
    const GuestAddr value_ptr = m.arg_ptr(3);
    const u64 value_size = m.arg(4);
    const GuestAddr previous_value = m.arg_ptr(5);
    const GuestAddr return_size = m.arg_ptr(6);
    const u64 handle_size = m.cpu_is_64bit() ? 8u : 4u;

    ipc::ipc_log(
        "UpdateProcThreadAttribute list=0x%llx attribute=0x%llx size=%llu",
        static_cast<unsigned long long>(list),
        static_cast<unsigned long long>(attribute),
        static_cast<unsigned long long>(value_size));

    if (list == 0 || flags != 0 || value_ptr == 0 || value_size == 0 ||
        previous_value != 0 || return_size != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // PROC_THREAD_ATTRIBUTE_COMPONENT_FILTER is not implemented. Fail with
    // ERROR_NOT_SUPPORTED: an unavailable component filter is an older-Windows
    // capability boundary. ERROR_INVALID_PARAMETER turns that optional
    // attribute into a process-launch failure.
    if (attribute == PROC_THREAD_ATTRIBUTE_COMPONENT_FILTER) {
        VITREO_TRACE(
            "[kernel32_ext] UpdateProcThreadAttribute(attribute=0x%llx) "
            "-> FALSE (unsupported attribute)\n",
            static_cast<unsigned long long>(attribute));
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    ProcThreadAttributeListState updated;
    {
        std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
        const auto found = m_proc_thread_attribute_lists.find(list);
        if (found == m_proc_thread_attribute_lists.end()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        if (found->second.attributes.contains(attribute) ||
            found->second.attribute_count >= found->second.capacity) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        updated = found->second;
    }

    if (attribute == PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE) {
        // The value is one HPCON by value. Rejecting this attribute is what
        // makes a ConPTY front-end (node-pty, Windows Terminal) fail to launch
        // its child at all, so it has to be accepted and carried to
        // CreateProcess rather than treated as unsupported.
        if (value_size != handle_size) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        // Unlike pointer-valued attributes, lpValue is the HPCON itself.
        // Microsoft Learn: Creating a Pseudoconsole session, preparing the
        // child process (UpdateProcThreadAttribute(..., hpc, sizeof(hpc), ...)).
        const u64 raw = value_ptr;
        updated.pseudo_console = raw;
        updated.attributes.insert(attribute);
        updated.attribute_count += 1;
        {
            std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
            const auto found = m_proc_thread_attribute_lists.find(list);
            if (found == m_proc_thread_attribute_lists.end()) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            found->second = updated;
        }
        VITREO_TRACE("[conpty] UpdateProcThreadAttribute(PSEUDOCONSOLE "
                     "HPCON=0x%llx)\n", static_cast<unsigned long long>(raw));
        m.set_return(1);
        return;
    }

    if (attribute == PROC_THREAD_ATTRIBUTE_HANDLE_LIST ||
        attribute == PROC_THREAD_ATTRIBUTE_JOB_LIST) {
        if (value_size % handle_size != 0) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        std::vector<Handle> handles;
        handles.reserve(static_cast<usize>(value_size / handle_size));
        for (u64 offset = 0; offset < value_size; offset += handle_size) {
            u64 raw_handle = 0;
            if (m.cpu_is_64bit()) {
                auto value = m_memory.read_u64(value_ptr + offset);
                if (value.is_err()) {
                    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                    m.set_return(0);
                    return;
                }
                raw_handle = value.value();
            } else {
                auto value = m_memory.read_u32(value_ptr + offset);
                if (value.is_err()) {
                    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                    m.set_return(0);
                    return;
                }
                raw_handle = value.value();
            }
            const Handle handle = static_cast<Handle>(raw_handle);
            if (raw_handle != handle || handle == CURRENT_PROCESS_PSEUDO ||
                handle == CURRENT_THREAD_PSEUDO || !m_handle_table ||
                !m_handle_table->is_valid(handle)) {
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }

            if (attribute == PROC_THREAD_ATTRIBUTE_HANDLE_LIST) {
                if ((m_handle_table->get_flags(handle) &
                     HandleFlags::Inherit) == 0) {
                    VITREO_TRACE(
                        "[kernel32_ext] UpdateProcThreadAttribute("
                        "handle=0x%llx) -> FALSE (non-inheritable handle)\n",
                        static_cast<unsigned long long>(raw_handle));
                    set_last_error(error_codes::ERROR_INVALID_HANDLE);
                    m.set_return(0);
                    return;
                }
            } else {
                std::lock_guard lock(m_job_mutex);
                if (m_handle_table->get_type(handle) != HandleType::Job ||
                    !m_jobs.contains(handle)) {
                    set_last_error(error_codes::ERROR_INVALID_HANDLE);
                    m.set_return(0);
                    return;
                }
            }
            handles.push_back(handle);
        }
        if (attribute == PROC_THREAD_ATTRIBUTE_HANDLE_LIST) {
            for (const Handle h : handles) {
                ipc::ipc_log(
                    "HANDLE_LIST entry h=0x%x type=%s flags=0x%x",
                    static_cast<unsigned>(h),
                    m_handle_table
                        ? handle_type_to_string(m_handle_table->get_type(h))
                        : "?",
                    m_handle_table ? m_handle_table->get_flags(h) : 0u);
            }
            updated.inherited_handles = std::move(handles);
        } else {
            updated.job_handles = std::move(handles);
        }
    } else if (attribute == PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY) {
        if (value_size != sizeof(u32) && value_size != sizeof(u64) &&
            value_size != sizeof(u64) * 2) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        std::array<u8, sizeof(u64) * 2> raw{};
        if (m_memory.read_bytes(value_ptr, raw.data(),
                                static_cast<usize>(value_size)).is_err()) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        std::memcpy(updated.mitigation_policy.data(), raw.data(), raw.size());
        updated.mitigation_policy_size = static_cast<u32>(value_size);
    } else if (attribute == PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY) {
        if (value_size != sizeof(u32)) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        auto policy = m_memory.read_u32(value_ptr);
        if (policy.is_err() || policy.value() == 0 ||
            (policy.value() &
             ~(PROCESS_CREATION_CHILD_PROCESS_RESTRICTED |
               PROCESS_CREATION_CHILD_PROCESS_OVERRIDE)) != 0 ||
            policy.value() ==
                (PROCESS_CREATION_CHILD_PROCESS_RESTRICTED |
                 PROCESS_CREATION_CHILD_PROCESS_OVERRIDE)) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        updated.child_process_policy = policy.value();
    } else {
        VITREO_TRACE(
            "[kernel32_ext] UpdateProcThreadAttribute(attribute=0x%llx) "
            "-> FALSE (unsupported attribute)\n",
            static_cast<unsigned long long>(attribute));
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }

    updated.attributes.insert(attribute);
    ++updated.attribute_count;
    {
        std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
        const auto found = m_proc_thread_attribute_lists.find(list);
        if (found == m_proc_thread_attribute_lists.end() ||
            found->second.attributes.contains(attribute) ||
            found->second.attribute_count >= found->second.capacity) {
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
        found->second = std::move(updated);
    }
    ipc::ipc_log(
        "UpdateProcThreadAttribute attribute=0x%llx -> TRUE",
        static_cast<unsigned long long>(attribute));
    m.set_return(1);
}

void Kernel32ExtManager::impl_DeleteProcThreadAttributeList(Marshaler& m) {
    const GuestAddr list = m.arg_ptr(0);
    std::lock_guard<std::mutex> lock(m_proc_thread_attribute_mutex);
    m_proc_thread_attribute_lists.erase(list);
    m.set_return(0);
}

} // namespace vitreo::winapi::kernel32
