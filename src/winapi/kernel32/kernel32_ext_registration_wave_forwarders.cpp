// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_wave_forwarders.cpp
/// @brief Extended kernel32 export table, part 7 of 9: wave 1/3/6 forwarders.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

#include "winapi/kernel32/system/kuser_shared_data.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/system/ntdll/thread/context64.hpp"
#include "winapi/advapi32/security/security.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/kernel32/memory/virtual_query.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "core/pe/loader/teb_setup.hpp"
#include "platform/macos/elevation_authorization.hpp"
#include "windowing/resources/resource_walker.hpp"

#include "capsule/vfs/vfs.hpp"
#include "capsule/vfs/filesystem.hpp"
#include "capsule/vfs/win_path.hpp"
#include "winapi/kernel32/environment/environment.hpp"
#include "winapi/system/ntdll/thread/restore_context64.hpp"

#include "winapi/system/ntdll/sync/slist.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"

#include <cstdio>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

void k32ext_VirtualAllocExNuma(Marshaler& m, Kernel32ExtManager& mgr) {
    (void)m.arg(5);
    mgr.impl_VirtualAllocEx(m);
}

void k32ext_GetSystemDEPPolicy(Marshaler& m) {
    m.set_return(kSystemDepPolicy);
}

void k32ext_K32GetProcessImageFileNameA(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_K32GetProcessImageFileName(m, false);
}

void k32ext_K32GetProcessImageFileNameW(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_K32GetProcessImageFileName(m, true);
}

void k32ext_K32EmptyWorkingSet(Marshaler& m) {
    if (m.arg(0) == 0) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void k32ext_K32EnumPageFilesW(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_K32EnumPageFiles(m, true);
}

void k32ext_K32EnumPageFilesA(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_K32EnumPageFiles(m, false);
}

void k32ext_QueryIdleProcessorCycleTime(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_QueryIdleProcessorCycleTime(m, false);
}

void k32ext_QueryIdleProcessorCycleTimeEx(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.impl_QueryIdleProcessorCycleTime(m, true);
}

void k32ext_PowerCreateRequest(Marshaler& m) {
    // A successful PowerCreateRequest must own an object releasable by
    // CloseHandle. Until host power assertions are supported, report
    // failure instead of manufacturing an unregistered handle.
    // https://learn.microsoft.com/windows/win32/api/winbase/nf-winbase-powercreaterequest
    std::fprintf(stderr, "[power] PowerCreateRequest: power requests are unsupported\n");
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(static_cast<u64>(-1));
}

void k32ext_PowerSetRequest(Marshaler& m) {
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0);
}

void k32ext_PowerClearRequest(Marshaler& m) {
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0);
}

// Registration order matters (thunk addresses follow it): rows are
// in the order the exports were pushed.
constexpr ExportRow<Kernel32ExtManager> kWaveForwarderExports[] = {
    // ------------------------------------------------------------------------
    // Wave 1: sync/thread/proc-attr APIs
    // ------------------------------------------------------------------------
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_InterlockedPopEntrySList>("InterlockedPopEntrySList", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_InitOnceExecuteOnce>("InitOnceExecuteOnce", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_RegisterWaitForSingleObject>("RegisterWaitForSingleObject", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_UnregisterWait>("UnregisterWait", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_UnregisterWaitEx>("UnregisterWaitEx", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateTimerQueue>("CreateTimerQueue", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateTimerQueueTimer>("CreateTimerQueueTimer", 0, 28),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ChangeTimerQueueTimer>("ChangeTimerQueueTimer", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DeleteTimerQueueTimer>("DeleteTimerQueueTimer", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DeleteTimerQueueEx>("DeleteTimerQueueEx", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DeleteTimerQueue>("DeleteTimerQueue", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadId>("GetThreadId", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadIOPendingFlag>(
        "GetThreadIOPendingFlag", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessIdOfThread>("GetProcessIdOfThread", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadTimes>("GetThreadTimes", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadContext>("GetThreadContext", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadContext>("SetThreadContext", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadGroupAffinity>("GetThreadGroupAffinity", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadGroupAffinity>("SetThreadGroupAffinity", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadInformation>("SetThreadInformation", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryThreadCycleTime>("QueryThreadCycleTime", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryProcessCycleTime>("QueryProcessCycleTime", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_InitializeProcThreadAttributeList>("InitializeProcThreadAttributeList", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_UpdateProcThreadAttribute>("UpdateProcThreadAttribute", 0, 28),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DeleteProcThreadAttributeList>("DeleteProcThreadAttributeList", 0, 4),

    // ------------------------------------------------------------------------
    // Wave 3 registrations
    // ------------------------------------------------------------------------
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateJobObjectA>("CreateJobObjectA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateJobObjectW>("CreateJobObjectW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_OpenJobObjectA>("OpenJobObjectA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_OpenJobObjectW>("OpenJobObjectW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AssignProcessToJobObject>("AssignProcessToJobObject", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryInformationJobObject>("QueryInformationJobObject", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetInformationJobObject>("SetInformationJobObject", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_TerminateJobObject>("TerminateJobObject", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ReadProcessMemory>("ReadProcessMemory", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WriteProcessMemory>("WriteProcessMemory", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_VirtualAllocEx>("VirtualAllocEx", 0, 20),
    // LPVOID VirtualAllocExNuma(HANDLE hProcess, LPVOID lpAddress, SIZE_T
    //     dwSize, DWORD flAllocationType, DWORD flProtect, DWORD nndPreferred)
    //
    // Identical to VirtualAllocEx apart from a preferred NUMA node, which is
    // ADVISORY -- Microsoft Learn describes it as a preference, and a
    // single-node machine satisfies every request from node 0. So the correct
    // implementation is VirtualAllocEx with the node ignored, and the extra
    // parameter simply consumed.
    //
    // It was a missing-export stub returning 0xFFFFFFFF. A stub that returns
    // NON-NULL from an allocator is uniquely damaging: the caller believes it
    // holds a reservation that does not exist. coreclr's GC reserves through
    // this, then commits into the range -- and the commit failed with
    // "no reservation", which surfaced as a C++ exception, an unwind, and
    // Fatal error 0x80131506 (COR_E_EXECUTIONENGINE) 372,556 instructions
    // into PowerShell 7.
    row<Kernel32ExtManager, k32ext_VirtualAllocExNuma>("VirtualAllocExNuma", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_VirtualFreeEx>("VirtualFreeEx", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_VirtualProtectEx>("VirtualProtectEx", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateRemoteThread>("CreateRemoteThread", 0, 28),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateRemoteThreadEx>("CreateRemoteThreadEx", 0, 32),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessHandleCount>("GetProcessHandleCount", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessWorkingSetSizeEx>("GetProcessWorkingSetSizeEx", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessWorkingSetSize>("GetProcessWorkingSetSize", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessWorkingSetSize>("SetProcessWorkingSetSize", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessWorkingSetSizeEx>("SetProcessWorkingSetSizeEx", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessMitigationPolicy>("GetProcessMitigationPolicy", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessMitigationPolicy>("SetProcessMitigationPolicy", 0, 12),
    // DEP_SYSTEM_POLICY_TYPE GetSystemDEPPolicy(void) (Learn): the system
    // policy, which KUSER_SHARED_DATA.NXSupportPolicy also publishes.
    row<Kernel32ExtManager, k32ext_GetSystemDEPPolicy>("GetSystemDEPPolicy", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessDEPPolicy>("SetProcessDEPPolicy", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessInformation>("SetProcessInformation", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessInformation>("GetProcessInformation", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CheckRemoteDebuggerPresent>("CheckRemoteDebuggerPresent", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AllocConsole>("AllocConsole", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FreeConsole>("FreeConsole", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetConsoleDisplayMode>("GetConsoleDisplayMode", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetConsoleWindow>("GetConsoleWindow", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateSemaphoreExW>("CreateSemaphoreExW", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateSemaphoreExA>("CreateSemaphoreExA", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstFileExA>("FindFirstFileExA", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstVolumeW>("FindFirstVolumeW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindNextVolumeW>("FindNextVolumeW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindVolumeClose>("FindVolumeClose", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetFinalPathNameByHandleW>("GetFinalPathNameByHandleW", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetFinalPathNameByHandleA>("GetFinalPathNameByHandleA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetFullPathNameA>("GetFullPathNameA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetTempFileNameA>("GetTempFileNameA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryDosDeviceW>("QueryDosDeviceW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryDosDeviceA>("QueryDosDeviceA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_LockFileEx>("LockFileEx", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_UnlockFileEx>("UnlockFileEx", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetFirmwareType>("GetFirmwareType", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetMaximumProcessorCount>("GetMaximumProcessorCount", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetMaximumProcessorGroupCount>("GetMaximumProcessorGroupCount", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetActiveProcessorCount>("GetActiveProcessorCount", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetActiveProcessorGroupCount>("GetActiveProcessorGroupCount", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPhysicallyInstalledSystemMemory>("GetPhysicallyInstalledSystemMemory", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetLogicalProcessorInformation>("GetLogicalProcessorInformation", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateMemoryResourceNotification>("CreateMemoryResourceNotification", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_QueryMemoryResourceNotification>("QueryMemoryResourceNotification", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DiscardVirtualMemory>("DiscardVirtualMemory", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_PrefetchVirtualMemory>("PrefetchVirtualMemory", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetDefaultDllDirectories>("SetDefaultDllDirectories", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AddDllDirectory>("AddDllDirectory", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_RemoveDllDirectory>("RemoveDllDirectory", 0, 4),
    // HANDLE CreateNamedPipe{A,W}(LPCTSTR, DWORD, DWORD, DWORD, DWORD, DWORD,
    //                             DWORD, LPSECURITY_ATTRIBUTES) -- 8 args,
    // stdcall_bytes = 32. Both forms are exported by kernel32; registering
    // only the wide one sent ANSI callers to the missing-export stub, which
    // returns 0xFFFFFFFF (== INVALID_HANDLE_VALUE) without setting a last
    // error, so the guest saw a failed create with GetLastError() == 0.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateNamedPipeA>("CreateNamedPipeA", 0, 32),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateNamedPipeW>("CreateNamedPipeW", 0, 32),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ConnectNamedPipe>("ConnectNamedPipe", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DisconnectNamedPipe>("DisconnectNamedPipe", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetNamedPipeClientProcessId>("GetNamedPipeClientProcessId", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetNamedPipeServerProcessId>("GetNamedPipeServerProcessId", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ClearCommError>("ClearCommError", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_EscapeCommFunction>("EscapeCommFunction", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCommModemStatus>("GetCommModemStatus", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCommState>("SetCommState", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCommTimeouts>("SetCommTimeouts", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcesses>("K32EnumProcesses", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleBaseNameA>("K32GetModuleBaseNameA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleBaseNameW>("K32GetModuleBaseNameW", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcessModules>("K32EnumProcessModules", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcessModulesEx>("K32EnumProcessModulesEx", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleFileNameExW>("K32GetModuleFileNameExW", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleInformation>("K32GetModuleInformation", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetPerformanceInfo>("K32GetPerformanceInfo", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetProcessMemoryInfo>("K32GetProcessMemoryInfo", 0, 12),
    row<Kernel32ExtManager, k32ext_K32GetProcessImageFileNameA>("K32GetProcessImageFileNameA", 0, 12),
    row<Kernel32ExtManager, k32ext_K32GetProcessImageFileNameW>("K32GetProcessImageFileNameW", 0, 12),
    // BOOL K32EmptyWorkingSet(HANDLE hProcess)
    //
    // Learn: https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-emptyworkingset
    // Equivalent to SetProcessWorkingSetSize(hProcess, -1, -1): a hint that
    // trims resident pages. Nothing about the guest's address space changes,
    // so there is no state to model -- only the handle check is observable.
    row<Kernel32ExtManager, k32ext_K32EmptyWorkingSet>("K32EmptyWorkingSet", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32QueryWorkingSetEx>("K32QueryWorkingSetEx", 0, 12),
    // API-completion slice E: process counters and page files (psapi_k32.cpp).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32QueryWorkingSet>("K32QueryWorkingSet", 0, 12),
    row<Kernel32ExtManager, k32ext_K32EnumPageFilesW>("K32EnumPageFilesW", 0, 8),
    row<Kernel32ExtManager, k32ext_K32EnumPageFilesA>("K32EnumPageFilesA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProcessIoCounters>("GetProcessIoCounters", 0, 8),
    row<Kernel32ExtManager, k32ext_QueryIdleProcessorCycleTime>("QueryIdleProcessorCycleTime", 0, 8),
    row<Kernel32ExtManager, k32ext_QueryIdleProcessorCycleTimeEx>("QueryIdleProcessorCycleTimeEx", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Module32FirstW>("Module32FirstW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Module32NextW>("Module32NextW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Process32FirstW>("Process32FirstW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Process32NextW>("Process32NextW", 0, 8),

    // ------------------------------------------------------------------------
    // Wave 6: Power* (exposed from kernel32.dll in newer SDKs)
    // ------------------------------------------------------------------------
    row<Kernel32ExtManager, k32ext_PowerCreateRequest>("PowerCreateRequest", 0, 4),
    row<Kernel32ExtManager, k32ext_PowerSetRequest>("PowerSetRequest", 0, 8),
    row<Kernel32ExtManager, k32ext_PowerClearRequest>("PowerClearRequest", 0, 8),
};
} // namespace

void append_wave_forwarder_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kWaveForwarderExports, mgr);
}

} // namespace vitreo::winapi::kernel32
