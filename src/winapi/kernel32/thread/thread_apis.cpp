// SPDX-License-Identifier: LGPL-2.1-only

/// @file thread_apis.cpp
/// @brief Thread priority, affinity, identity, times, context and APC exports.
///
/// Thread priority, affinity and group affinity, processor number and stack
/// limits, OpenThread, GetThreadId / GetProcessIdOfThread, GetThreadTimes,
/// Get/SetThreadContext, SetThreadInformation, QueryThreadCycleTime and
/// QueueUserAPC on Kernel32ExtManager.

#include "ipc/process_registry.hpp"
#include "winapi/kernel32/system/processor_topology.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/thread_context.hpp"
#include "winapi/common/thread_times_oracle.hpp"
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
#include "winapi/system/ntdll/nt_thread_information.hpp"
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
#include <pthread.h>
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

// =============================================================================
// Thread
// =============================================================================

void Kernel32ExtManager::impl_SetThreadPriority(Marshaler& m) {
    // BOOL SetThreadPriority(HANDLE hThread, int nPriority)
    const Handle h = static_cast<Handle>(m.arg(0));
    const i32 priority = static_cast<i32>(static_cast<u32>(m.arg(1)));
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const u32 error = m_thread_manager->set_thread_priority(h, priority);
    if (error != 0) set_last_error(error);
    m.set_return(error == 0 ? 1u : 0u);
}

void Kernel32ExtManager::impl_GetThreadPriority(Marshaler& m) {
    // int GetThreadPriority(HANDLE hThread)
    const Handle h = static_cast<Handle>(m.arg(0));
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0x7FFFFFFFu);
        return;
    }
    m.set_return(static_cast<u64>(static_cast<u32>(
        m_thread_manager->get_thread_priority(h))));
}

void Kernel32ExtManager::impl_GetCurrentProcessorNumber(Marshaler& m) {
    // DWORD GetCurrentProcessorNumber(void)
    // Learn: the processor the calling thread is running on. That is the host
    // processor macOS scheduled it on, or the one its affinity pins it to
    // (platform::current_processor), the same processor CPUID reports.
    m.set_return(platform::current_processor());
}

void Kernel32ExtManager::impl_GetCurrentProcessorNumberEx(Marshaler& m) {
    // VOID GetCurrentProcessorNumberEx(PPROCESSOR_NUMBER ProcNumber)
    // PROCESSOR_NUMBER { WORD Group; BYTE Number; BYTE Reserved; }; one group.
    const GuestAddr out = m.arg_ptr(0);
    if (out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    (void)m.write_u16(out + 0, 0);
    (void)m.write_u8(out + 2, static_cast<u8>(platform::current_processor()));
    (void)m.write_u8(out + 3, 0);
    m.set_return(1);
}

// NT_TIB sits at offset 0 of the TEB. StackBase is the high end of the stack
// (one past the last usable byte) and StackLimit the low end; the loader
// writes both in teb_setup.cpp / guest_thread_context.cpp.
//   x64: +0x08 StackBase, +0x10 StackLimit
//   x86: +0x04 StackBase, +0x08 StackLimit
bool Kernel32ExtManager::current_thread_stack_bounds(Marshaler& m, u64& low,
                                                     u64& high) const {
    auto* cpu = m.cpu();
    if (cpu == nullptr) return false;
    const bool is64 = cpu->is_64bit();
    const GuestAddr teb = static_cast<GuestAddr>(
        is64 ? cpu->seg.gs_desc.base : cpu->seg.fs_desc.base);
    if (teb == 0) return false;

    if (is64) {
        auto base = m.memory().read_u64(teb + 0x08);
        auto limit = m.memory().read_u64(teb + 0x10);
        if (base.is_err() || limit.is_err()) return false;
        high = base.value();
        // Learn: LowLimit is the lower boundary of the stack the system
        // ALLOCATED -- TEB DeallocationStack, not StackLimit, which is only
        // the committed bottom and sits above the overflow guard.
        auto allocation_base = m.memory().read_u64(teb + 0x1478);
        low = allocation_base.is_ok() && allocation_base.value() != 0
                  ? allocation_base.value()
                  : limit.value();
    } else {
        auto base = m.memory().read_u32(teb + 0x04);
        auto limit = m.memory().read_u32(teb + 0x08);
        if (base.is_err() || limit.is_err()) return false;
        high = base.value();
        low = limit.value();
    }
    // A TEB whose stack fields were never filled in must not be reported as a
    // zero-length stack at address 0: callers use these bounds to decide
    // whether ESP/RSP is on the thread stack.
    return high > low && low != 0;
}

void Kernel32ExtManager::impl_GetCurrentThreadStackLimits(Marshaler& m) {
    // VOID GetCurrentThreadStackLimits(PULONG_PTR LowLimit,
    //                                  PULONG_PTR HighLimit)
    //
    // Learn: "Retrieves the boundaries of the stack that was allocated by the
    // system for the current thread." No return value and no failure path --
    // callers compare the current stack pointer against the two bounds, so
    // writing nothing (which the missing-export stub did) leaves them
    // comparing against uninitialized stack.
    const GuestAddr low_ptr = m.arg_ptr(0);
    const GuestAddr high_ptr = m.arg_ptr(1);

    u64 low = 0;
    u64 high = 0;
    (void)current_thread_stack_bounds(m, low, high);

    if (low_ptr != 0) (void)m.write_ptr(low_ptr, low);
    if (high_ptr != 0) (void)m.write_ptr(high_ptr, high);
    VITREO_TRACE("[k32ext] GetCurrentThreadStackLimits() -> [0x%llx, 0x%llx)\n",
                 static_cast<unsigned long long>(low),
                 static_cast<unsigned long long>(high));
}

void Kernel32ExtManager::impl_SetThreadStackGuarantee(Marshaler& m) {
    // BOOL SetThreadStackGuarantee(PULONG StackSizeInBytes)
    //
    // Learn: in/out. On return the parameter holds the PREVIOUS guarantee.
    // Zero in queries without changing anything. A request smaller than the
    // current guarantee succeeds but is ignored -- the guarantee can never
    // shrink. The value cannot exceed the reserved stack size.
    //
    // Measured on both bitnesses (tools/oracle_probe/stack_guarantee_rules_probe
    // .expected / .x86.expected): requests round up to a page, and a non-zero
    // one to at least 0x2000 on x64 and 0x1000 on x86; a rounded request of
    // the reserve minus two pages or more fails with ERROR_INVALID_PARAMETER
    // and still writes back the current guarantee; a NULL pointer is
    // dereferenced (STATUS_ACCESS_VIOLATION in the caller).
    const GuestAddr size_ptr = m.arg_ptr(0);
    auto requested_read = m.read_u32(size_ptr);
    if (requested_read.is_err()) {
        (void)m.raise_access_violation(false, size_ptr);
        return;
    }
    const u32 raw_request = requested_read.value();

    // The guarantee is per thread, so key it off the calling thread's TEB.
    auto* cpu = m.cpu();
    const bool is64 = cpu == nullptr || cpu->is_64bit();
    const GuestAddr teb =
        cpu == nullptr ? 0
                       : static_cast<GuestAddr>(cpu->is_64bit()
                                                    ? cpu->seg.gs_desc.base
                                                    : cpu->seg.fs_desc.base);
    constexpr u32 kPageSize = 0x1000u;
    u32 requested = 0;
    if (raw_request != 0) {
        const u64 rounded = (static_cast<u64>(raw_request) + (kPageSize - 1)) &
                            ~static_cast<u64>(kPageSize - 1);
        const u64 minimum = is64 ? 0x2000u : 0x1000u;
        requested = static_cast<u32>(std::min<u64>(std::max(rounded, minimum), 0xFFFFF000u));
    }

    u32 previous = 0;
    {
        std::lock_guard<std::mutex> lock(m_thread_stack_guarantee_mutex);
        previous = m_thread_stack_guarantee[teb];
    }

    // "This value cannot be larger than the reserved stack size."
    if (requested > previous) {
        u64 low = 0;
        u64 high = 0;
        if (current_thread_stack_bounds(m, low, high) &&
            static_cast<u64>(requested) + 2u * kPageSize >= (high - low)) {
            (void)m.write_u32(size_ptr, previous);
            set_last_error(error_codes::ERROR_INVALID_PARAMETER);
            m.set_return(0);
            return;
        }
    }

    u32 effective = 0;
    {
        std::lock_guard<std::mutex> lock(m_thread_stack_guarantee_mutex);
        auto& stored = m_thread_stack_guarantee[teb];
        // Never shrinks.
        if (requested > stored) stored = requested;
        effective = stored;
    }
    if (cpu != nullptr) cpu->stack_guarantee = effective;
    if (cpu != nullptr && !cpu->is_64bit() && teb != 0) {
        (void)m.write_u32(teb + 0xF78, effective);  // TEB32 GuaranteedStackBytes
    }

    // Measured on Windows (tools/oracle_probe/stack_guarantee_probe.c): the
    // value lands in TEB.GuaranteedStackBytes (+0x1748), and the guard region
    // -- where STATUS_STACK_OVERFLOW is raised -- grows to cover it. Its top
    // is DeallocationStack + 0x2000 + max(0x2000, guarantee): + 0x4000 by
    // default, + 0x13000 for a 0x11000 guarantee, both measured, so the
    // handler gets the guarantee plus a page to run on. Recording the value without moving the guard is what let Mono's
    // overflow handler (which asks for this) overrun a 12 KiB recovery area.
    if (cpu != nullptr && cpu->is_64bit() && teb != 0) {
        (void)m.write_u32(teb + 0x1748, effective);
        const u64 deallocation = m.read_u64(teb + 0x1478).value_or(0);
        const u64 limit = m.read_u64(teb + 0x10).value_or(0);
        if (deallocation != 0 && m_virtual_memory_manager != nullptr) {
            const u64 guard_top =
                deallocation + 0x2000 + std::max<u64>(0x2000, effective);
            if (cpu->sp() <= guard_top) {
                // The thread already stands where the guard would go.
                set_last_error(error_codes::ERROR_INVALID_PARAMETER);
                m.set_return(0);
                return;
            }
            u32 old_protect = 0;
            if (m_virtual_memory_manager->virtual_protect(
                    deallocation + 0x1000, guard_top - (deallocation + 0x1000),
                    PAGE_NOACCESS, &old_protect)) {
                if (limit < guard_top) (void)m.write_u64(teb + 0x10, guard_top);
            }
        }
    }

    (void)m.write_u32(size_ptr, previous);
    VITREO_TRACE("[k32ext] SetThreadStackGuarantee(%u) -> prev=%u\n",
                 requested, previous);
    m.set_return(1); // TRUE
}

void Kernel32ExtManager::impl_SetThreadAffinityMask(Marshaler& m) {
    // DWORD_PTR SetThreadAffinityMask(HANDLE hThread, DWORD_PTR dwThreadAffinityMask)
    // Measured (tools/oracle_probe/processor_topology_probe "sta", x86 = x64):
    // a mask naming no processor of the process affinity (0 included) fails
    // with ERROR_INVALID_PARAMETER; a mask partly outside it succeeds and keeps
    // the part inside; success returns the previous mask and leaves the last
    // error alone.
    const Handle thread = static_cast<Handle>(m.arg(0));
    const u64 requested =
        processor_topology::guest_affinity(m, m.arg(1)) & process_affinity_mask(m);
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (requested == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    u64 previous = 0;
    if (const u32 error = m_thread_manager->set_thread_affinity(thread, requested, previous); error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    m.set_return(effective_thread_affinity(m, previous));
}

void Kernel32ExtManager::impl_SetThreadIdealProcessor(Marshaler& m) {
    // DWORD SetThreadIdealProcessor(HANDLE hThread, DWORD dwIdealProcessor)
    // Learn: returns the previous ideal processor, (DWORD)-1 on failure;
    // MAXIMUM_PROCESSORS queries. Measured ("stip", x86 = x64): any number at
    // or above the processor count also leaves the ideal processor unchanged
    // and returns it; the last error is untouched.
    const Handle thread = static_cast<Handle>(m.arg(0));
    const u32 requested = static_cast<u32>(m.arg(1));
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    u32 previous = 0;
    const bool set = requested < processor_topology::processor_count();
    if (const u32 error = m_thread_manager->thread_ideal_processor(
            thread, ThreadManager::THREAD_SET_INFORMATION, set, requested, previous);
        error != 0) {
        set_last_error(error);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    m.set_return(previous);
}

void Kernel32ExtManager::impl_GetThreadIdealProcessorEx(Marshaler& m) {
    // BOOL GetThreadIdealProcessorEx(HANDLE hThread, PPROCESSOR_NUMBER lpIdealProcessor)
    // Learn: the handle needs THREAD_QUERY_INFORMATION.
    const Handle thread = static_cast<Handle>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || m_thread_manager == nullptr) {
        set_last_error(out == 0 ? error_codes::ERROR_INVALID_PARAMETER : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    u32 ideal = 0;
    if (const u32 error = m_thread_manager->thread_ideal_processor(
            thread, ThreadManager::THREAD_QUERY_INFORMATION, false, 0, ideal);
        error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    (void)m.write_u16(out + 0, 0);
    (void)m.write_u8(out + 2, static_cast<u8>(ideal));
    (void)m.write_u8(out + 3, 0);
    m.set_return(1);
}

void Kernel32ExtManager::impl_SetThreadIdealProcessorEx(Marshaler& m) {
    // BOOL SetThreadIdealProcessorEx(HANDLE hThread, PPROCESSOR_NUMBER lpIdealProcessor,
    //                                PPROCESSOR_NUMBER lpPreviousIdealProcessor)
    // Measured ("stipex", x86 = x64): a group other than 0, a number at or
    // above the processor count, or a non-zero Reserved byte fails with
    // ERROR_INVALID_PARAMETER and leaves the previous-processor buffer alone;
    // lpPreviousIdealProcessor may be NULL. A NULL lpIdealProcessor is not
    // measured and is refused the same way.
    const Handle thread = static_cast<Handle>(m.arg(0));
    const GuestAddr wanted = m.arg_ptr(1);
    const GuestAddr previous_out = m.arg_ptr(2);
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    bool valid = false;
    u32 number = 0;
    if (wanted != 0) {
        const auto group = m.read_u16(wanted);
        const auto processor = m.read_u8(wanted + 2);
        const auto reserved = m.read_u8(wanted + 3);
        valid = group.is_ok() && processor.is_ok() && reserved.is_ok() && group.value() == 0 &&
                reserved.value() == 0 && processor.value() < processor_topology::processor_count();
        if (valid) number = processor.value();
    }
    if (!valid) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    u32 previous = 0;
    if (const u32 error = m_thread_manager->thread_ideal_processor(
            thread, ThreadManager::THREAD_SET_INFORMATION, true, number, previous);
        error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    if (previous_out != 0) {
        (void)m.write_u16(previous_out + 0, 0);
        (void)m.write_u8(previous_out + 2, static_cast<u8>(previous));
        (void)m.write_u8(previous_out + 3, 0);
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_OpenThread(Marshaler& m) {
    // HANDLE OpenThread(DWORD dwDesiredAccess, BOOL bInheritHandle, DWORD dwThreadId)
    // Learn: handle is granted only dwDesiredAccess; bInheritHandle sets
    // HANDLE_FLAG_INHERIT (thread_lifecycle_probe OPEN_INHERIT / SUSPEND_NO_ACCESS).
    const u32 desired_access = static_cast<u32>(m.arg(0));
    const bool inherit = m.arg32(1) != 0;
    const u32 thread_id = static_cast<u32>(m.arg(2));
    const u32 flags = inherit ? HandleFlags::Inherit : 0;

    if (m_thread_manager != nullptr) {
        Handle h = m_thread_manager->open_thread(thread_id, desired_access, flags);
        if (h != 0) {
            VITREO_TRACE("[kernel32_ext] OpenThread(access=0x%x, inherit=%u, tid=%u) -> 0x%x\n",
                        desired_access, inherit ? 1u : 0u, thread_id, h);
            m.set_return(static_cast<u64>(h));
            return;
        }
    }

    // CreateProcess primary threads live outside ThreadManager (child process).
    // A process other than the creator finds the owner through the process
    // registry, where every process publishes its primary thread's ID.
    {
        bool known = false;
        {
            std::lock_guard lock(m_external_thread_mutex);
            known = m_external_primary_by_tid.contains(thread_id);
        }
        if (!known && thread_id != 0) {
            if (const auto owner = ipc::primary_thread_owner(thread_id);
                owner.has_value() && static_cast<pid_t>(*owner) != ::getpid()) {
                if (auto* process = ipc::track_process(static_cast<pid_t>(*owner))) {
                    if (process->client_id.load() == 0) {
                        process->client_id.store(ipc::windows_process_id_for_host(*owner));
                    }
                    std::lock_guard lock(m_external_thread_mutex);
                    m_external_primary_by_tid.try_emplace(
                        thread_id, ExternalPrimaryThread{process, 0, thread_id});
                }
            }
        }
    }
    {
        std::lock_guard lock(m_external_thread_mutex);
        const auto by_tid = m_external_primary_by_tid.find(thread_id);
        if (by_tid != m_external_primary_by_tid.end() &&
            m_handle_table != nullptr) {
            const Handle h = m_handle_table->allocate(
                HandleType::Thread, nullptr, flags, desired_access);
            if (h != NULL_HANDLE) {
                m_external_primary_handles.emplace(h, thread_id);
                VITREO_TRACE(
                    "[kernel32_ext] OpenThread(tid=%u) -> 0x%x (external)\n",
                    thread_id, h);
                m.set_return(static_cast<u64>(h));
                return;
            }
        }
    }

    VITREO_TRACE("[kernel32_ext] OpenThread(tid=%u) -> NULL (not found)\n", thread_id);
    set_last_error(error_codes::ERROR_INVALID_PARAMETER);
    m.set_return(0);
}


void Kernel32ExtManager::impl_QueueUserAPC(Marshaler& m) {
    // DWORD QueueUserAPC(PAPCFUNC pfnAPC, HANDLE hThread, ULONG_PTR dwData)
    // Learn: nonzero on success; APC runs only in an alertable wait on the
    // target thread (FIFO). Do not return success without enqueueing.
    const GuestAddr pfn = m.arg_ptr(0);
    const Handle thread = static_cast<Handle>(m.arg(1));
    const u64 data = m.arg(2);

    // A NULL pfnAPC is not rejected: Windows queues it and the target faults
    // when it is delivered (thread_lifecycle_probe QUEUEAPC_NULL_FN ret=1).
    if (!m_thread_manager) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    // Learn QueueUserAPC: the handle needs THREAD_SET_CONTEXT.
    if (const u32 error = m_thread_manager->thread_handle_error(
            thread, ThreadManager::THREAD_SET_CONTEXT);
        error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }

    // Detect terminate-in-progress for ERROR_GEN_FAILURE (Learn).
    if (thread != ThreadManager::get_current_thread()) {
        GuestThread* gt = m_thread_manager->get_thread_by_handle(thread);
        if (gt == nullptr) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        if (gt->terminated) {
            set_last_error(error_codes::ERROR_GEN_FAILURE);
            m.set_return(0);
            return;
        }
    } else {
        GuestThread* gt =
            m_thread_manager->get_thread(m_thread_manager->get_current_thread_id());
        if (gt != nullptr && gt->terminated) {
            set_last_error(error_codes::ERROR_GEN_FAILURE);
            m.set_return(0);
            return;
        }
    }

    if (!m_thread_manager->queue_user_apc(thread, pfn, data)) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }

    ipc::ipc_log("[k32ext] QueueUserAPC pfn=0x%llx thread=0x%x data=0x%llx\n",
                 static_cast<unsigned long long>(pfn), thread,
                 static_cast<unsigned long long>(data));
    m.set_return(1);
}

// BOOL GetThreadIOPendingFlag(HANDLE hThread, PBOOL lpIOIsPending)
// Learn: the handle needs THREAD_QUERY_INFORMATION; *lpIOIsPending is TRUE
// while the thread has any I/O request pending. It is
// NtQueryInformationThread(ThreadIsIoPending). Measured
// (thread_io_pending_probe, x86 = x64): a non-thread or bad handle is
// ERROR_INVALID_HANDLE, too few rights (THREAD_QUERY_LIMITED_INFORMATION
// included) ERROR_ACCESS_DENIED, and *lpIOIsPending is left alone on failure.
void Kernel32ExtManager::impl_GetThreadIOPendingFlag(Marshaler& m) {
    const GuestAddr out = m.arg_ptr(1);
    u32 pending = 0;
    const u32 status = m_ntdll_ext_manager == nullptr ? 0xC0000008u
        : thread_io_pending_status(*m_ntdll_ext_manager, m.arg(0), m.cpu_is_64bit(), pending);
    if (status != 0) {
        set_last_error(status == 0xC0000022u ? error_codes::ERROR_ACCESS_DENIED
                                             : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    // kernelbase stores the queried ULONG through the pointer itself; an
    // unwritable one is an access fault there (not measured: the probe does
    // not pass one). Report it rather than write nowhere.
    if (out == 0 || m.memory().write_u32(out, pending).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_GetThreadId(Marshaler& m) {
    const u64 raw = m.arg(0);
    const bool pseudo = m.cpu_is_64bit() ? raw == ~u64{1}
                                       : static_cast<u32>(raw) == static_cast<u32>(-2);
    // A HANDLE is pointer-sized, even though our real handle namespace is
    // 32-bit. Native x64 rejects upper bits and a zero-extended pseudo handle;
    // truncating first would turn either into a different valid handle.
    if (m.cpu_is_64bit() && !pseudo &&
        (raw > UINT32_MAX || raw == static_cast<u32>(-2))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const Handle h = static_cast<Handle>(raw);
    u32 tid = 0;
    u32 error = error_codes::ERROR_INVALID_HANDLE;
    if (!pseudo) {
        std::lock_guard lock(m_external_thread_mutex);
        const auto handle_it = m_external_primary_handles.find(h);
        if (handle_it != m_external_primary_handles.end() && m_handle_table &&
            m_handle_table->get_type(h) == HandleType::Thread) {
            const u32 query = ThreadManager::THREAD_QUERY_INFORMATION |
                              ThreadManager::THREAD_QUERY_LIMITED_INFORMATION;
            if (m_handle_table->get_access(h) & query) {
                tid = handle_it->second;
            } else {
                error = error_codes::ERROR_ACCESS_DENIED;
            }
            if (tid == 0) set_last_error(error);
            m.set_return(tid);
            return;
        }
    }
    // Resolve and read the ID while the owning manager holds its lifecycle
    // mutex, so closing the final handle cannot free the thread mid-query.
    if (m_thread_manager) {
        tid = m_thread_manager->thread_id_for_handle(
            h, ThreadManager::THREAD_QUERY_LIMITED_INFORMATION, error);
    }
    // Learn GetThreadId; native thread_id_access_probe in both ABIs. Success
    // preserves last-error, including for a terminated but retained thread.
    if (tid == 0) set_last_error(error);
    m.set_return(tid);
}

// Learn GetProcessIdOfThread; process_id_of_thread_probe records the rights,
// handle-width and post-exit behavior for both guest ABIs. External primary
// threads belong to their child process, including after its handle closes.
void Kernel32ExtManager::impl_GetProcessIdOfThread(Marshaler& m) {
    const u64 raw = m.arg(0);
    const bool pseudo = m.cpu_is_64bit() ? raw == ~u64{1}
                                       : static_cast<u32>(raw) == static_cast<u32>(-2);
    if (m.cpu_is_64bit() && !pseudo &&
        (raw > UINT32_MAX || raw == static_cast<u32>(-2))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const Handle h = static_cast<Handle>(raw);
    if (!pseudo) {
        std::lock_guard lock(m_external_thread_mutex);
        const auto handle_it = m_external_primary_handles.find(h);
        if (handle_it != m_external_primary_handles.end() && m_handle_table &&
            m_handle_table->get_type(h) == HandleType::Thread) {
            const u32 query = ThreadManager::THREAD_QUERY_INFORMATION |
                              ThreadManager::THREAD_QUERY_LIMITED_INFORMATION;
            if (!(m_handle_table->get_access(h) & query)) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
                m.set_return(0);
                return;
            }
            const auto found = m_external_primary_by_tid.find(handle_it->second);
            if (found != m_external_primary_by_tid.end() &&
                found->second.process != nullptr) {
                // ProcessObject is stable through host-process teardown;
                // this query does not borrow an object from a closed HANDLE.
                // The Windows client ID, not the host pid (Learn
                // GetProcessIdOfThread: "the process identifier").
                const u32 client = found->second.process->client_id.load(
                    std::memory_order_acquire);
                m.set_return(client != 0
                    ? client
                    : ipc::windows_process_id_for_host(
                          static_cast<u32>(found->second.process->pid)));
                return;
            }
        }
    }
    u32 error = error_codes::ERROR_INVALID_HANDLE;
    if (m_thread_manager && m_process_manager &&
        m_thread_manager->thread_id_for_handle(
            h, ThreadManager::THREAD_QUERY_LIMITED_INFORMATION, error) != 0) {
        m.set_return(m_process_manager->get_current_process_id());
        return;
    }
    set_last_error(error);
    m.set_return(0);
}

void Kernel32ExtManager::impl_GetThreadTimes(Marshaler& m) {
    const u64 raw = m.arg(0);
    const bool x64 = m.cpu_is_64bit();
    const bool pseudo = x64 ? raw == ~u64{1}
                            : static_cast<u32>(raw) == static_cast<u32>(-2);
    if (x64 && !pseudo && (raw > UINT32_MAX || raw == static_cast<u32>(-2))) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    const Handle handle = static_cast<Handle>(raw);
    if (!pseudo) {
        std::lock_guard lock(m_external_thread_mutex);
        if (m_external_primary_handles.contains(handle) && m_handle_table &&
            m_handle_table->get_type(handle) == HandleType::Thread) {
            const u32 query = ThreadManager::THREAD_QUERY_INFORMATION |
                              ThreadManager::THREAD_QUERY_LIMITED_INFORMATION;
            if (!(m_handle_table->get_access(handle) & query)) {
                set_last_error(error_codes::ERROR_ACCESS_DENIED);
            } else {
                static std::atomic<bool> reported{false};
                if (!reported.exchange(true))
                    std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!GetThreadTimes: cross-process thread CPU accounting\n");
                set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
            }
            m.set_return(0);
            return;
        }
    }
    std::array<u64, 4> times{};
    u32 error = error_codes::ERROR_INVALID_HANDLE;
    if (!m_thread_manager || !m_thread_manager->get_thread_times(handle, times, error)) {
        if (error == error_codes::ERROR_CALL_NOT_IMPLEMENTED) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true))
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!GetThreadTimes: host thread CPU counters unavailable\n");
        }
        set_last_error(error);
        m.set_return(0);
        return;
    }
    // Native oracle: writes are sequential; bad outputs raise rather than
    // return ERROR_NOACCESS. x86 writes low/high separately; x64 writes 8B.
    auto fault = [&](GuestAddr address, usize size) {
        auto* cpu = m.cpu();
        if (!cpu) return;
        for (usize offset = 0; offset < size; ++offset) {
            if (offset > std::numeric_limits<GuestAddr>::max() - address ||
                !m_memory.is_range_writable(address + offset, 1, x64)) {
                if (offset <= std::numeric_limits<GuestAddr>::max() - address)
                    address += offset;
                break;
            }
        }
        auto& pending = cpu->pending_raise;
        pending.clear();
        pending.active = true;
        pending.code = nt_status::STATUS_ACCESS_VIOLATION;
        pending.num_args = 2;
        pending.args[0] = 1;
        pending.args[1] = address;
    };
    static_assert(sizeof(u64) == thread_times_oracle::FILETIME_SIZE);
    for (usize index = 0; index < times.size(); ++index) {
        const GuestAddr pointer = m.arg_ptr(index + 1);
        if (x64) {
            if (!m_memory.write_u64(pointer, times[index]).is_ok()) {
                fault(pointer, sizeof(u64));
                return;
            }
        } else {
            if (!m_memory.write_u32(pointer, static_cast<u32>(times[index])).is_ok()) {
                fault(pointer, sizeof(u32));
                return;
            }
            const GuestAddr high = pointer + thread_times_oracle::FILETIME_HIGH;
            if (!m_memory.write_u32(high, static_cast<u32>(times[index] >> 32)).is_ok()) {
                fault(high, sizeof(u32));
                return;
            }
        }
    }
    m.set_return(1);
}

// GetThreadContext / SetThreadContext are NtGet/NtSetContextThread with the
// status reported through the last error; success leaves it untouched
// (thread_context_probe).
void Kernel32ExtManager::impl_GetThreadContext(Marshaler& m) {
    const u32 status = nt_get_context_thread(m, m_thread_manager, m.arg(0), m.arg_ptr(1));
    if (status != 0) set_last_error(thread_context_status_to_win32(status));
    m.set_return(status == 0 ? 1 : 0);
}

void Kernel32ExtManager::impl_SetThreadContext(Marshaler& m) {
    const u32 status = nt_set_context_thread(m, m_thread_manager, m.arg(0), m.arg_ptr(1));
    if (status != 0) set_last_error(thread_context_status_to_win32(status));
    m.set_return(status == 0 ? 1 : 0);
}

void Kernel32ExtManager::impl_GetThreadGroupAffinity(Marshaler& m) {
    // BOOL GetThreadGroupAffinity(HANDLE hThread, PGROUP_AFFINITY GroupAffinity)
    // The thread's affinity in the single group (processor_topology_probe "gtga").
    const Handle thread = static_cast<Handle>(m.arg(0));
    const GuestAddr out = m.arg_ptr(1);
    if (out == 0 || m_thread_manager == nullptr) {
        set_last_error(out == 0 ? error_codes::ERROR_INVALID_PARAMETER : error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    u64 stored = 0;
    if (const u32 error = m_thread_manager->get_thread_affinity(thread, stored); error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    if (!processor_topology::write_group_affinity(m, out, effective_thread_affinity(m, stored), 0)) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void Kernel32ExtManager::impl_SetThreadGroupAffinity(Marshaler& m) {
    // BOOL SetThreadGroupAffinity(HANDLE hThread, const GROUP_AFFINITY* GroupAffinity,
    //                             PGROUP_AFFINITY PreviousGroupAffinity)
    // Measured (processor_topology_probe "stga", x86 = x64):
    // - a group other than 0, a non-zero Reserved word, or a mask with any
    //   processor outside the group fails with ERROR_INVALID_PARAMETER and
    //   leaves PreviousGroupAffinity alone (unlike SetThreadAffinityMask, a
    //   partly-outside mask is not trimmed);
    // - a zero mask succeeds without changing the affinity;
    // - PreviousGroupAffinity may be NULL; when given it receives the prior
    //   affinity.
    const Handle thread = static_cast<Handle>(m.arg(0));
    const GuestAddr wanted_at = m.arg_ptr(1);
    const GuestAddr previous_at = m.arg_ptr(2);
    processor_topology::GroupAffinity wanted;
    if (wanted_at == 0 || !processor_topology::read_group_affinity(m, wanted_at, wanted) ||
        wanted.group != 0 || !wanted.reserved_zero ||
        (wanted.mask & ~processor_topology::guest_affinity(m, processor_topology::processor_mask())) != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (m_thread_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    u64 previous = 0;
    const u32 error = wanted.mask == 0
        ? m_thread_manager->get_thread_affinity(thread, previous)
        : m_thread_manager->set_thread_affinity(thread, wanted.mask & process_affinity_mask(m), previous);
    if (error != 0) {
        set_last_error(error);
        m.set_return(0);
        return;
    }
    if (previous_at != 0 &&
        !processor_topology::write_group_affinity(m, previous_at, effective_thread_affinity(m, previous), 0)) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

// BOOL SetThreadInformation(HANDLE hThread, THREAD_INFORMATION_CLASS,
//                           LPVOID ThreadInformation, DWORD ThreadInformationSize)
// Learn: only ThreadMemoryPriority and ThreadPowerThrottling are supported.
// Validation order and errors measured by power_throttling_probe.c (x86 = x64):
// the structure is checked before the handle; THREAD_SET_INFORMATION is
// required (THREAD_SET_LIMITED_INFORMATION -> ERROR_ACCESS_DENIED).
void Kernel32ExtManager::impl_SetThreadInformation(Marshaler& m) {
    // processthreadsapi.h THREAD_INFORMATION_CLASS (SDK 10.0.26100).
    enum : u32 {
        ThreadMemoryPriority = 0,
        ThreadAbsoluteCpuPriority = 1,
        ThreadDynamicCodePolicy = 2,
        ThreadPowerThrottling = 3,
    };
    const Handle thread = static_cast<Handle>(m.arg(0));
    const u32 info_class = static_cast<u32>(m.arg(1));
    const GuestAddr info = m.arg_ptr(2);
    const u32 size = static_cast<u32>(m.arg(3));
    auto fail = [&](u32 error) {
        set_last_error(error);
        m.set_return(0);
    };
    GuestAddr faulted = 0;
    auto read = [&](u32 offset, u32& out) {
        auto value = m_memory.read_u32(info + offset);
        if (value.is_err()) {
            faulted = info + offset;
            return false;
        }
        out = value.value();
        return true;
    };
    // Windows reads the structure in user mode: an unreadable one faults.
    auto fault = [&] {
        if (!m.raise_access_violation(false, faulted)) {
            fail(error_codes::ERROR_NOACCESS);
        }
    };

    switch (info_class) {
    case ThreadMemoryPriority: {
        // MEMORY_PRIORITY_INFORMATION { ULONG MemoryPriority; }; winnt.h
        // MEMORY_PRIORITY_VERY_LOW 1 .. NORMAL 5 (LOWEST 0 is refused).
        if (size != 4) return fail(error_codes::ERROR_BAD_LENGTH);
        u32 priority = 0;
        if (!read(0, priority)) return fault();
        if (priority < 1 || priority > 5) {
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
        // Memory priority orders working-set trimming; Vitreo never trims a
        // guest working set, so the recorded priority has nothing to reorder.
        const u32 error = m_thread_manager != nullptr
            ? m_thread_manager->set_thread_memory_priority(thread, priority)
            : error_codes::ERROR_INVALID_HANDLE;
        if (error != 0) return fail(error);
        m.set_return(1);
        return;
    }
    case ThreadPowerThrottling: {
        u32 version = 0, control = 0, state = 0;
        if (size >= 12 &&
            (!read(0, version) || !read(4, control) || !read(8, state))) {
            return fault();
        }
        u32 error = validate_thread_power_throttling(size, version, control, state);
        if (error == 0) {
            error = m_thread_manager != nullptr
                ? m_thread_manager->set_thread_power_throttling(thread, control, state)
                : error_codes::ERROR_INVALID_HANDLE;
        }
        if (error != 0) return fail(error);
        m.set_return(1);
        return;
    }
    case ThreadDynamicCodePolicy: {
        // A ULONG; Learn: THREAD_DYNAMIC_CODE_ALLOW (1) opts the thread out of
        // the process's arbitrary-code-guard policy, which is honoured only
        // when that policy has AllowThreadOptOut. Measured
        // (tools/oracle_probe/firefox_noise_probe.c, x86 = x64, no ACG): a
        // size other than 4 is ERROR_BAD_LENGTH; only the current-thread
        // pseudo handle is accepted (a real handle to the same thread is
        // ERROR_INVALID_PARAMETER); 0 succeeds, 1 is ERROR_ACCESS_DENIED
        // (no opt-out policy to honour), anything else
        // ERROR_INVALID_PARAMETER. Vitreo processes never run under ACG,
        // so 0 has nothing to change.
        if (size != 4) return fail(error_codes::ERROR_BAD_LENGTH);
        constexpr Handle kCurrentThreadPseudo = static_cast<Handle>(0xFFFFFFFEu);
        if ((static_cast<u64>(thread) & 0xFFFFFFFFu) != kCurrentThreadPseudo)
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        u32 value = 0;
        if (!read(0, value)) return fault();
        if (value == 1) return fail(error_codes::ERROR_ACCESS_DENIED);
        if (value != 0) return fail(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(1);
        return;
    }
    case ThreadAbsoluteCpuPriority: {
        if (size != 4) return fail(error_codes::ERROR_BAD_LENGTH);
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED kernel32!SetThreadInformation: ThreadAbsoluteCpuPriority\n");
        }
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
    default:
        return fail(error_codes::ERROR_INVALID_PARAMETER);
    }
}

void Kernel32ExtManager::impl_QueryThreadCycleTime(Marshaler& m) {
    GuestAddr p = m.arg_ptr(1);
    if (p) (void)m_memory.write_u64(p, 0);
    m.set_return(1);
}

} // namespace vitreo::winapi::kernel32
