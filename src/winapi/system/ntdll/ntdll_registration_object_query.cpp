// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_object_query.cpp
/// @brief Extended ntdll export table, part 3 of 11: semaphore, virtual-memory
///        and system queries, section calls, NtGetNextThread and privileges.
///
/// A contiguous slice of the table that make_ntdll_ext_exports builds
/// (see ntdll_registration.cpp). The slice boundaries follow the table's
/// registration order, which matters: ordinals come from the
/// running `ordinal++` counter and ModuleManager derives the service
/// veneers from entry order. Do not reorder entries or call the parts out
/// of order.

#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/core/export_table.hpp"
#include "ipc/process_handle.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>
#include <unistd.h>

namespace vitreo::winapi::inline ntdll {

namespace {

// NTSTATUS NtGetNextThread(HANDLE ProcessHandle, HANDLE ThreadHandle,
//   ACCESS_MASK DesiredAccess, ULONG HandleAttributes, ULONG Flags,
//   PHANDLE NewThreadHandle)
// Undocumented (dbgcore.dll's minidump writer imports it); measured by
// tools/oracle_probe/s4_ntgetnextthread_probe.c, x86 == x64: threads come
// in creation order starting with the main thread; the end is
// STATUS_NO_MORE_ENTRIES; Flags != 0 is STATUS_INVALID_PARAMETER; a bad
// process or thread handle is STATUS_INVALID_HANDLE; *NewThreadHandle is
// 0 on every failure; OBJ_INHERIT makes the new handle inheritable.
void ntdll_NtGetNextThread(Marshaler& m, NtdllExtManager& mgr) {
            constexpr u32 kStatusNoMoreEntries = 0x8000001A;
            constexpr u32 kStatusInvalidParameter = 0xC000000D;
            constexpr u32 kStatusNotImplemented = 0xC0000002;
            constexpr u32 kObjInherit = 0x2;
            const u64 process_handle = m.arg(0);
            const u64 thread_handle = m.arg(1);
            const u32 access = m.arg32(2);
            const u32 attributes = m.arg32(3);
            const u32 flags = m.arg32(4);
            const GuestAddr out = m.arg_ptr(5);
            auto write_out = [&](u64 value) {
                if (out == 0) return;
                if (m.cpu_is_64bit()) {
                    (void)m.memory().write_u64(out, value);
                } else {
                    (void)m.memory().write_u32(out, static_cast<u32>(value));
                }
            };
            write_out(0);
            if (flags != 0) {
                m.set_return(kStatusInvalidParameter);
                return;
            }
            HandleTable* handles = mgr.handle_table();
            ThreadManager* threads = mgr.thread_manager();
            if (handles == nullptr || threads == nullptr) {
                m.set_return(nt_status::STATUS_INVALID_HANDLE);
                return;
            }
            const bool pseudo = static_cast<u32>(process_handle) == 0xFFFFFFFFu;
            if (!pseudo) {
                const Handle h = static_cast<Handle>(process_handle);
                if (handles->get_type(h) != HandleType::Process) {
                    m.set_return(nt_status::STATUS_INVALID_HANDLE);
                    return;
                }
                auto* process = handles->get_as<ipc::ProcessObject>(h, HandleType::Process);
                if (process == nullptr || process->pid != ::getpid()) {
                    // Another process's threads live in another host process.
                    static std::atomic<bool> logged{false};
                    if (!logged.exchange(true)) {
                        std::fprintf(stderr,
                            "[vitreo] UNIMPLEMENTED ntdll!NtGetNextThread: "
                            "threads of another process\n");
                    }
                    m.set_return(kStatusNotImplemented);
                    return;
                }
            }
            std::vector<u32> tids = threads->list_thread_ids();
            std::sort(tids.begin(), tids.end());
            usize next = 0;
            if (thread_handle != 0) {
                const Handle th = static_cast<Handle>(thread_handle);
                GuestThread* current = handles->get_type(th) == HandleType::Thread
                    ? threads->get_thread_by_handle(th) : nullptr;
                if (current == nullptr) {
                    m.set_return(nt_status::STATUS_INVALID_HANDLE);
                    return;
                }
                const u32 after = current->thread_id;
                next = static_cast<usize>(
                    std::upper_bound(tids.begin(), tids.end(), after) - tids.begin());
            }
            for (; next < tids.size(); ++next) {
                const Handle opened = threads->open_thread(
                    tids[next], access,
                    (attributes & kObjInherit) != 0 ? HandleFlags::Inherit : 0);
                if (opened == NULL_HANDLE || opened == INVALID_HANDLE) continue;
                write_out(opened);
                m.set_return(nt_status::STATUS_SUCCESS);
                return;
            }
            m.set_return(kStatusNoMoreEntries);
}

// NTSTATUS RtlAcquirePrivilege(PULONG Privilege, ULONG NumPriv,
//   ULONG Flags, PVOID* ReturnedState) / VOID RtlReleasePrivilege(PVOID)
// Enabling privileges for the caller (by default on a thread
// impersonation copy of the process token) is not modelled by the
// capsule token layer, so acquisition fails and no state is
// handed out; a release can therefore only receive NULL.
void ntdll_RtlAcquirePrivilege(Marshaler& m) {
            const GuestAddr state_out = m.arg_ptr(3);
            if (state_out != 0) {
                if (m.cpu_is_64bit()) {
                    (void)m.memory().write_u64(state_out, 0);
                } else {
                    (void)m.memory().write_u32(state_out, 0);
                }
            }
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                std::fprintf(stderr,
                    "[vitreo] UNIMPLEMENTED ntdll!RtlAcquirePrivilege: "
                    "privilege acquisition (thread/process token)\n");
            }
            m.set_return(0xC0000002u);  // STATUS_NOT_IMPLEMENTED
}

void ntdll_RtlReleasePrivilege(Marshaler& m) { (void)m.arg_ptr(0);
}

// The ordinals here are placeholders: append_object_query_exports gives
// each appended row the next value of the running `ordinal` counter, in
// row order, exactly as each `ordinal++` push did.
constexpr ExportRow<NtdllExtManager> kObjectQueryExports[] = {
    // NtQuerySemaphore(HANDLE, SEMAPHORE_INFORMATION_CLASS, PVOID, ULONG, PULONG)
    // Resolved via GetProcAddress(ntdll) and called through the pointer. A
    // miss leaves EAX=0 and faults at EIP=0 (STATUS_ILLEGAL_INSTRUCTION).
    row<NtdllExtManager, ntdll::impl_NtQuerySemaphore>("NtQuerySemaphore", 0, 20),
    row<NtdllExtManager, ntdll::impl_NtQuerySemaphore>("ZwQuerySemaphore", 0, 20),
    // NtQueryVirtualMemory (6 args, stdcall_bytes=24)
    row<NtdllExtManager, ntdll::impl_NtQueryVirtualMemory>("NtQueryVirtualMemory", 0, 24),
    // NtQuerySystemInformation (4 args, stdcall_bytes=16). The cast picks the
    // NtdllExtManager overload over ntdll.hpp's NtdllManager one.
    row<NtdllExtManager, static_cast<void (*)(Marshaler&, NtdllExtManager&)>(
                             ntdll::impl_NtQuerySystemInformation)>("NtQuerySystemInformation", 0, 16),
    row<NtdllExtManager, ntdll::impl_NtQuerySection>("NtQuerySection", 0, 20),
    row<NtdllExtManager, ntdll::impl_NtCreateSection>("NtCreateSection", 0, 28),
    row<NtdllExtManager, ntdll::impl_NtMapViewOfSection>("NtMapViewOfSection", 0, 40),
    row<NtdllExtManager, ntdll::impl_NtUnmapViewOfSection>("NtUnmapViewOfSection", 0, 8),
    row<NtdllExtManager, ntdll_NtGetNextThread>("NtGetNextThread", 0, 24),
    row<NtdllExtManager, ntdll_RtlAcquirePrivilege>("RtlAcquirePrivilege", 0, 16),
    row<NtdllExtManager, ntdll_RtlReleasePrivilege>("RtlReleasePrivilege", 0, 4),
};

}  // namespace

void append_object_query_exports(NtdllExtManager& mgr,
                                 DllExports& exports, u16& ordinal) {
    const usize first = exports.entries.size();
    append_rows(exports, kObjectQueryExports, mgr);
    for (usize i = first; i < exports.entries.size(); ++i) {
        exports.entries[i].ordinal = ordinal++;
    }
}

} // namespace vitreo::winapi::ntdll
