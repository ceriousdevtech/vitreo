// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_process_misc.cpp
/// @brief Extended kernel32 export table, part 5 of 9: priority, times, locks, comm, Toolhelp.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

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
#include <vitreo/hresult.hpp>
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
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

#include "winapi/kernel32/system/kuser_shared_data.hpp"

#include <cstdio>
#include <mutex>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

// =============================================================================
// Inline handlers (bodies moved verbatim from the registration lambdas)
// =============================================================================

void kernel32_SetPriorityClass(Marshaler& m, Kernel32ExtManager& mgr) {
        // NULL → ERROR_INVALID_HANDLE (process_contract_probe.expected;
        // Learn treats an invalid hProcess as failure with that class of error).
        if (m.arg(0) == 0) {
            set_last_error(error_codes::ERROR_INVALID_HANDLE);
            m.set_return(0);
            return;
        }
        mgr.impl_SetPriorityClass(m);
}

void kernel32_GetPriorityClass(Marshaler& m, Kernel32ExtManager& mgr) {
            if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
            mgr.impl_GetPriorityClass(m);
}

void kernel32_GetProcessTimes(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_GetProcessTimes(m);
}

// BOOL GetSystemTimeAdjustment(PDWORD lpTimeAdjustment,
//                              PDWORD lpTimeIncrement,
//                              PBOOL lpTimeAdjustmentDisabled)
// lpTimeIncrement is the clock interrupt period (the 15.625 ms tick this
// process's clock advances by). The guest never adjusts the clock -- the
// host keeps it synchronized -- which is what lpTimeAdjustmentDisabled =
// TRUE means, with the adjustment equal to the increment (~sta rows:
// 0x2625a, 0x2625a, 1).
void kernel32_GetSystemTimeAdjustment(Marshaler& m) {
            const GuestAddr adjustment = m.arg_ptr(0);
            const GuestAddr increment = m.arg_ptr(1);
            const GuestAddr disabled = m.arg_ptr(2);
            if (m.memory().write_u32(adjustment, kClockTickInterval100ns).is_err() ||
                m.memory().write_u32(increment, kClockTickInterval100ns).is_err() ||
                m.memory().write_u32(disabled, 1).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0);
                return;
            }
            m.set_return(1);
}

// BOOL SetSystemTimeAdjustment(DWORD dwTimeAdjustment, BOOL
//                              bTimeAdjustmentDisabled)
// Learn: needs SE_SYSTEMTIME_NAME enabled in the caller's token, else
// FALSE / ERROR_PRIVILEGE_NOT_HELD. A guest never steers the host clock,
// so every call is that refusal.
void kernel32_SetSystemTimeAdjustment(Marshaler& m) {
            (void)m.arg(0);
            (void)m.arg(1);
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!SetSystemTimeAdjustment: "
                                     "the host clock is never adjusted by a guest\n");
            });
            set_last_error(error_codes::ERROR_PRIVILEGE_NOT_HELD);
            m.set_return(0);
}

// FARPROC DelayLoadFailureHook(LPCSTR pszDllName, LPCSTR pszProcName)
// For a (DLL, procedure) pair kernelbase has no failure stub for, Windows
// raises the noncontinuable exception ERROR_DELAY_LOAD_FAILED (0x505)
// whose two parameters are the two argument pointers as passed
// (dlhook_exc rows; flags 1 on x86, 0x81 on x64 as for RaiseException).
// For pairs it does know (user32!MessageBoxW, shell32!ShellExecuteW) it
// returns a kernelbase stub that fails the call; that per-DLL stub table
// is not modelled, so every pair raises.
void kernel32_DelayLoadFailureHook(Marshaler& m) {
            const u64 dll = m.arg(0);
            const u64 proc = m.arg(1);
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!DelayLoadFailureHook: "
                                     "kernelbase's per-DLL failure stubs; every pair raises "
                                     "ERROR_DELAY_LOAD_FAILED\n");
            });
            auto* cpu = m.cpu();
            if (cpu == nullptr) {
                m.set_return(0);
                return;
            }
            constexpr u32 kErrorDelayLoadFailed = 1285;
            cpu->pending_raise.active = true;
            cpu->pending_raise.code = kErrorDelayLoadFailed;
            cpu->pending_raise.flags = 0x1u | (cpu->is_64bit() ? 0x80u : 0u);
            cpu->pending_raise.num_args = 2;
            cpu->pending_raise.args[0] = dll;
            cpu->pending_raise.args[1] = proc;
            m.set_return(0);
}

void kernel32_EnumResourceLanguagesA(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(1) == 0 && m.arg(2) == 0) { set_last_error(0x715u /*ERROR_RESOURCE_TYPE_NOT_FOUND*/); m.set_return(0); return; }
        mgr.impl_EnumResourceLanguagesA(m);
}

void kernel32_EnumResourceLanguagesW(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(1) == 0 && m.arg(2) == 0) { set_last_error(0x715u /*ERROR_RESOURCE_TYPE_NOT_FOUND*/); m.set_return(0); return; }
        mgr.impl_EnumResourceLanguagesW(m);
}

void kernel32_LockFile(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_LockFile(m);
}

void kernel32_UnlockFile(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_UnlockFile(m);
}

void kernel32_GlobalAddAtomW(Marshaler& m, Kernel32ExtManager& mgr) {
            if (m.arg(0) == 0) {  m.set_return(0); return; }
            mgr.impl_GlobalAddAtomW(m);
}

void kernel32_CancelIo(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_CancelIo(m);
}

void kernel32_CreateDirectoryA(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_PATH_NOT_FOUND); m.set_return(0); return; }
        mgr.impl_CreateDirectoryA(m);
}

void kernel32_ReleaseSemaphore(Marshaler& m, Kernel32ExtManager& mgr) {
        // Learn / handles_waits_probe: NULL hSemaphore → ERROR_INVALID_HANDLE.
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_ReleaseSemaphore(m);
}

void kernel32_Process32First(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_BAD_LENGTH); m.set_return(0); return; }
        mgr.impl_Process32First(m);
}

// GetProductInfo (5 args, stdcall_bytes=20)
// BOOL GetProductInfo(DWORD dwOSMajorVersion, DWORD dwOSMinorVersion,
//   DWORD dwSpMajorVersion, DWORD dwSpMinorVersion, PDWORD pdwReturnedProductType)
void kernel32_GetProductInfo(Marshaler& m) {
            u32 maj = static_cast<u32>(m.arg(0));
            u32 min = static_cast<u32>(m.arg(1));
            (void)m.arg(2); (void)m.arg(3);
            GuestAddr out_ptr = m.arg_ptr(4);
            // Real Windows fails when major version < 6 or out_ptr is NULL.
            if (maj < 6 || out_ptr == 0) {
                if (out_ptr != 0) (void)m.write_u32(out_ptr, 0u); // PRODUCT_UNDEFINED
                m.set_return(0);
                return;
            }
            (void)min;
            // PRODUCT_PROFESSIONAL = 0x30
            (void)m.write_u32(out_ptr, 0x30u);
            VITREO_TRACE("[kernel32_ext] GetProductInfo -> TRUE (PRODUCT_PROFESSIONAL)\n");
            m.set_return(1); // TRUE
}

// RegisterApplicationRestart (2 args, stdcall_bytes=8)
// HRESULT RegisterApplicationRestart(PCWSTR pwzCommandline, DWORD dwFlags)
//
// Registering it matters mainly for the ABI. Falling through to the generic
// missing-export stub returned 0xFFFFFFFF *and* cleaned up zero bytes,
// because that stub cannot know a missing function's stdcall argument size.
// For this two-argument stdcall that leaks 8 bytes of the caller's stack on
// every call.
//
// Vitreo has no Windows Restart Manager, so the registration's actual
// side effect (relaunch this process after a crash or update) does not
// happen and the call must not claim success. Parameter validation still
// mirrors Windows so callers that probe for E_INVALIDARG see it.
void kernel32_RegisterApplicationRestart(Marshaler& m) {
            constexpr u32 RESTART_MAX_CMD_LINE = 1024;
            // RESTART_NO_CRASH | NO_HANG | NO_PATCH | NO_REBOOT
            constexpr u32 VALID_FLAGS = 0xF;
            constexpr u32 E_INVALIDARG_HR = 0x80070057;
            constexpr u32 E_FAIL_HR = 0x80004005;

            const GuestAddr cmdline_ptr = m.arg_ptr(0);
            const u32 flags = static_cast<u32>(m.arg(1));

            if ((flags & ~VALID_FLAGS) != 0) {
                m.set_return(E_INVALIDARG_HR);
                return;
            }
            if (cmdline_ptr != 0) {
                auto text = m.read_wide_string(cmdline_ptr);
                if (text.is_ok() && text.value().size() > RESTART_MAX_CMD_LINE) {
                    m.set_return(E_INVALIDARG_HR);
                    return;
                }
            }
            VITREO_TRACE("[k32ext] RegisterApplicationRestart(flags=0x%x) -> "
                         "E_FAIL (no restart manager)\n", flags);
            m.set_return(E_FAIL_HR);
}

// HRESULT GetApplicationRestartSettings(HANDLE hProcess, PWSTR
//     pwzCommandline, PDWORD pcchSize, PDWORD pdwFlags)
// Nothing is ever registered here (RegisterApplicationRestart above
// refuses), so a valid query is Windows' unregistered answer:
// HRESULT_FROM_WIN32(ERROR_NOT_FOUND) with *pcchSize = 0 and pdwFlags
// untouched (and allowed NULL). A NULL process or size pointer is
// E_INVALIDARG (getrestart rows).
void kernel32_GetApplicationRestartSettings(Marshaler& m, Kernel32ExtManager& mgr) {
            constexpr u32 kHrInvalidArg = 0x80070057u;
            const u64 process = m.arg(0);
            const GuestAddr size_ptr = m.arg_ptr(2);
            if (process == 0 || size_ptr == 0) {
                m.set_return(kHrInvalidArg);
                return;
            }
            bool other = false;
            if (const u32 error = mgr.query_process_access(process, false, other)) {
                m.set_return(hresult_from_win32(error));
                return;
            }
            if (m.memory().write_u32(size_ptr, 0).is_err()) {
                m.set_return(kHrInvalidArg);
                return;
            }
            m.set_return(0x80070490u);
}

// HRESULT UnregisterApplicationRestart(void): S_OK whether or not a
// registration exists (unregrestart none).
void kernel32_UnregisterApplicationRestart(Marshaler& m) { m.set_return(0); }

// InterlockedFlushSList (1 arg, stdcall_bytes=4)
// PSLIST_ENTRY InterlockedFlushSList(PSLIST_HEADER ListHead)
// Atomically remove all entries and return the old head.
void kernel32_InterlockedFlushSList(Marshaler& m, Kernel32ExtManager& mgr) {
            const GuestAddr head = m.arg_ptr(0);
            m.set_return(head == 0 ? 0
                                   : slist::flush(mgr.memory(), head, m.cpu_is_64bit()));
}

// PSLIST_ENTRY InterlockedPushListSListEx(PSLIST_HEADER, PSLIST_ENTRY List,
//                                         PSLIST_ENTRY ListEnd, ULONG Count)
void kernel32_InterlockedPushListSListEx(Marshaler& m, Kernel32ExtManager& mgr) {
            const GuestAddr head = m.arg_ptr(0);
            const GuestAddr list = m.arg_ptr(1);
            const GuestAddr list_end = m.arg_ptr(2);
            const u32 count = static_cast<u32>(m.arg(3));
            if (head == 0 || list == 0 || list_end == 0) {
                m.set_return(0);
                return;
            }
            m.set_return(slist::push_list(mgr.memory(), head, list, list_end,
                                          count, m.cpu_is_64bit()));
}

// InterlockedPushListSList: same contract. On x86 it is __fastcall, which
// this export path does not marshal, so that bitness fails loudly.
void kernel32_InterlockedPushListSList(Marshaler& m, Kernel32ExtManager& mgr) {
            if (!m.cpu_is_64bit()) {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!InterlockedPushListSList: "
                                     "x86 __fastcall entry\n");
                m.set_return(0);
                return;
            }
            const GuestAddr head = m.arg_ptr(0);
            const GuestAddr list = m.arg_ptr(1);
            const GuestAddr list_end = m.arg_ptr(2);
            const u32 count = static_cast<u32>(m.arg(3));
            if (head == 0 || list == 0 || list_end == 0) {
                m.set_return(0);
                return;
            }
            m.set_return(slist::push_list(mgr.memory(), head, list, list_end,
                                          count, true));
}

using K32 = Kernel32ExtManager;

// =============================================================================
// Priority, times, profile, locks, atoms, comm, Toolhelp (observed with CPU-Z)
// =============================================================================
// Rows in registration order (it matters: see the file comment).
constexpr ExportRow<K32> kProcessMiscExports[] = {
    row<K32, kernel32_SetPriorityClass>("SetPriorityClass", 0, 8),
    row<K32, kernel32_GetPriorityClass>("GetPriorityClass", 0, 4),
    row<K32, kernel32_GetProcessTimes>("GetProcessTimes", 0, 20),
    row<K32, &K32::impl_GetSystemTimes>("GetSystemTimes", 0, 12),
    row<K32, kernel32_GetSystemTimeAdjustment>("GetSystemTimeAdjustment", 0, 12),
    row<K32, kernel32_SetSystemTimeAdjustment>("SetSystemTimeAdjustment", 0, 8),
    row<K32, kernel32_DelayLoadFailureHook>("DelayLoadFailureHook", 0, 8),
    row<K32, &K32::impl_GetProfileIntA>("GetProfileIntA", 0, 12),
    row<K32, &K32::impl_GetProfileIntW>("GetProfileIntW", 0, 12),
    row<K32, &K32::impl_ConvertDefaultLocale>("ConvertDefaultLocale", 0, 4),
    // FindResourceExA: previously unregistered, so it fell through to the
    // generic missing-export stub whose stdcall_bytes=0 leaks the 4 args off
    // the stack.
    row<K32, &K32::impl_FindResourceExA>("FindResourceExA", 0, 16),
    row<K32, &K32::impl_FindResourceExW>("FindResourceExW", 0, 16),
    row<K32, kernel32_EnumResourceLanguagesA>("EnumResourceLanguagesA", 0, 20),
    row<K32, kernel32_EnumResourceLanguagesW>("EnumResourceLanguagesW", 0, 20),
    row<K32, kernel32_LockFile>("LockFile", 0, 20),
    row<K32, kernel32_UnlockFile>("UnlockFile", 0, 20),
    row<K32, kernel32_GlobalAddAtomW>("GlobalAddAtomW", 0, 4),
    row<K32, &K32::impl_GlobalFindAtomW>("GlobalFindAtomW", 0, 4),
    row<K32, &K32::impl_GlobalDeleteAtom>("GlobalDeleteAtom", 0, 4),
    row<K32, &K32::impl_GlobalGetAtomNameW>("GlobalGetAtomNameW", 0, 12),
    row<K32, &K32::impl_PurgeComm>("PurgeComm", 0, 8),
    row<K32, &K32::impl_GetCommState>("GetCommState", 0, 8),
    row<K32, &K32::impl_GetCommTimeouts>("GetCommTimeouts", 0, 8),
    row<K32, &K32::impl_GetOverlappedResult>("GetOverlappedResult", 0, 16),
    // BOOL GetOverlappedResultEx(HANDLE, LPOVERLAPPED, LPDWORD, DWORD, BOOL)
    row<K32, &K32::impl_GetOverlappedResultEx>("GetOverlappedResultEx", 0, 20),
    row<K32, kernel32_CancelIo>("CancelIo", 0, 4),
    row<K32, &K32::impl_SetDllDirectoryA>("SetDllDirectoryA", 0, 4),
    row<K32, kernel32_CreateDirectoryA>("CreateDirectoryA", 0, 8),
    row<K32, &K32::impl_GetTempPathA>("GetTempPathA", 0, 8),
    // DeleteFileA is implemented in file_ops.cpp against the VFS; the copy
    // that used to live here returned TRUE without deleting anything.
    row<K32, &K32::impl_GetWindowsDirectoryA>("GetWindowsDirectoryA", 0, 8),
    row<K32, &K32::impl_GetSystemDirectoryA>("GetSystemDirectoryA", 0, 8),
    row<K32, kernel32_ReleaseSemaphore>("ReleaseSemaphore", 0, 12),
    // CreateSemaphoreW: arg0 is lpSemaphoreAttributes, which is OPTIONAL --
    // NULL is the overwhelmingly common call. Do not reject it.
    row<K32, &K32::impl_CreateSemaphoreW>("CreateSemaphoreW", 0, 16),
    row<K32, &K32::impl_QueueUserAPC>("QueueUserAPC", 0, 12),
    row<K32, &K32::impl_CreateToolhelp32Snapshot>("CreateToolhelp32Snapshot", 0, 8),
    row<K32, kernel32_Process32First>("Process32First", 0, 8),
    row<K32, &K32::impl_Process32Next>("Process32Next", 0, 8),
    // Thread32First/Next. A fail-thunk returns 0xFFFFFFFF and breaks a
    // Toolhelp thread walk.
    row<K32, &K32::impl_Thread32First>("Thread32First", 0, 8),
    row<K32, &K32::impl_Thread32Next>("Thread32Next", 0, 8),
    row<K32, &K32::impl_InterlockedExchangeAdd>("InterlockedExchangeAdd", 0, 8),
    row<K32, &K32::impl_GlobalMemoryStatus>("GlobalMemoryStatus", 0, 4),
    row<K32, kernel32_GetProductInfo>("GetProductInfo", 0, 20),
    // USHORT RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture,
    //   PVOID* BackTrace, PULONG BackTraceHash)
    row<K32, impl_RtlCaptureStackBackTrace>("RtlCaptureStackBackTrace", 0, 16),
    // BOOL WaitNamedPipe*(LPCTSTR lpNamedPipeName, DWORD nTimeOut)
    row<K32, &K32::impl_WaitNamedPipeA>("WaitNamedPipeA", 0, 8),
    row<K32, &K32::impl_WaitNamedPipeW>("WaitNamedPipeW", 0, 8),
    // BOOL CallNamedPipe*(LPCTSTR, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, DWORD)
    row<K32, &K32::impl_CallNamedPipeA>("CallNamedPipeA", 0, 28),
    row<K32, &K32::impl_CallNamedPipeW>("CallNamedPipeW", 0, 28),
    // BOOL TransactNamedPipe(HANDLE, LPVOID lpInBuffer, DWORD nInBufferSize,
    //   LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesRead,
    //   LPOVERLAPPED lpOverlapped)
    row<K32, &K32::impl_TransactNamedPipe>("TransactNamedPipe", 0, 28),
    row<K32, kernel32_RegisterApplicationRestart>("RegisterApplicationRestart", 0, 8),
    row<K32, kernel32_GetApplicationRestartSettings>("GetApplicationRestartSettings", 0, 16),
    row<K32, kernel32_UnregisterApplicationRestart>("UnregisterApplicationRestart", 0, 0),
    // BOOL SetNamedPipeHandleState(HANDLE hNamedPipe, LPDWORD lpMode,
    //   LPDWORD lpMaxCollectionCount, LPDWORD lpCollectDataTimeout)
    // Stub: accept without doing anything.
    row<K32, &K32::impl_SetNamedPipeHandleState>("SetNamedPipeHandleState", 0, 16),
    row<K32, &K32::impl_GetNamedPipeHandleStateW>("GetNamedPipeHandleStateW", 0, 28),
    // BOOL GetNamedPipeInfo(HANDLE hNamedPipe, LPDWORD lpFlags,
    //   LPDWORD lpOutBufferSize, LPDWORD lpInBufferSize,
    //   LPDWORD lpMaxInstances)
    row<K32, &K32::impl_GetNamedPipeInfo>("GetNamedPipeInfo", 0, 20),
    row<K32, kernel32_InterlockedFlushSList>("InterlockedFlushSList", 0, 4),
    row<K32, kernel32_InterlockedPushListSListEx>("InterlockedPushListSListEx", 0, 16),
    row<K32, kernel32_InterlockedPushListSList>("InterlockedPushListSList", 0, 0),
    // SIZE_T VirtualQueryEx(HANDLE hProcess, LPCVOID lpAddress,
    //   PMEMORY_BASIC_INFORMATION lpBuffer, SIZE_T dwLength)
    row<K32, &K32::impl_VirtualQueryEx>("VirtualQueryEx", 0, 16),
    // Appended so earlier entries keep their thunk addresses.
    row<K32, &K32::impl_GetNamedPipeHandleStateA>("GetNamedPipeHandleStateA", 0, 28),
};

}  // namespace

void append_process_misc_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    // mgr is bound by reference, as the lambdas captured it: it outlives the
    // registry.
    append_rows(exports, kProcessMiscExports, mgr);
}

} // namespace vitreo::winapi::kernel32
