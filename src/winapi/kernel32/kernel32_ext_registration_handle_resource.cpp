// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_handle_resource.cpp
/// @brief Extended kernel32 export table, part 3 of 9: handles, IOCP, resources, console, time zone.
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

#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

void k32ext_DuplicateHandle(Marshaler& m, Kernel32ExtManager& mgr) {
        // hTargetProcessHandle may be NULL with DUPLICATE_CLOSE_SOURCE
        // (Learn); impl_DuplicateHandle decides that case.
        if (m.arg(0) == 0 || m.arg(1) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_DuplicateHandle(m);
}

void k32ext_SetHandleInformation(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_SetHandleInformation(m);
}

void k32ext_FlushFileBuffers(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_FlushFileBuffers(m);
}

void k32ext_GetFileTime(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_GetFileTime(m);
}

void k32ext_GetFileInformationByHandle(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_GetFileInformationByHandle(m);
}

void k32ext_CreateIoCompletionPort(Marshaler& m, Kernel32ExtManager& mgr) {
            if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
            mgr.impl_CreateIoCompletionPort(m);
}

// IsBadReadPtr(const void* lp, UINT_PTR ucb) -- Vitreo guest pointers passed
// by real apps are valid; report readable (FALSE). (2 args)
void k32ext_IsBadReadPtr(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg(1); m.set_return(0); }

// IsBadCodePtr(FARPROC lpfn) -- report executable (FALSE). (1 arg)
void k32ext_IsBadCodePtr(Marshaler& m) { (void)m.arg_ptr(0); m.set_return(0); }

// IsBadStringPtrA/W(lpsz, ucchMax) -- report valid string (FALSE). (2 args)
void k32ext_IsBadStringPtrA(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg(1); m.set_return(0); }
void k32ext_IsBadStringPtrW(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg(1); m.set_return(0); }

// VirtualLock(lpAddress, dwSize) -- pages are always resident here. TRUE. (2 args)
void k32ext_VirtualLock(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg(1); m.set_return(1); }

// VirtualUnlock(lpAddress, dwSize) -- TRUE. (2 args)
void k32ext_VirtualUnlock(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg(1); m.set_return(1); }

// SetVolumeLabelA(lpRootPathName, lpVolumeName) -- the capsule VFS has no
// persistent volume label; accept the request. (2 args)
void k32ext_SetVolumeLabelA(Marshaler& m) { (void)m.arg_ptr(0); (void)m.arg_ptr(1); m.set_return(1); }

void k32ext_ReadConsoleW(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_ReadConsoleW(m);
}

void k32ext_SetStdHandle(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
        mgr.impl_SetStdHandle(m);
}

void k32ext_RemoveDirectoryA(Marshaler& m, Kernel32ExtManager& mgr) {
        if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_PATH_NOT_FOUND); m.set_return(0); return; }
        mgr.impl_RemoveDirectoryA(m);
}

void k32ext_GetDiskFreeSpaceExW(Marshaler& m, Kernel32ExtManager& mgr) {
            // Real Windows treats NULL lpDirectoryName as the root of the
            // current drive and returns TRUE. The out pointers may be NULL
            // (caller doesn't care about them). Fall through to the impl,
            // which already accepts NULL path.
            mgr.impl_GetDiskFreeSpaceExW(m);
}

using K = Kernel32ExtManager;

constexpr ExportRow<K> kHandleResourceExports[] = {
    row<K, k32ext_DuplicateHandle>("DuplicateHandle", 0, 28),                 // 7 args
    row<K, k32ext_SetHandleInformation>("SetHandleInformation", 0, 12),       // 3 args
    // GetHandleInformation (2 args). A recipient verifies an adopted handle
    // with this API before wrapping it.
    row<K, &K::impl_GetHandleInformation>("GetHandleInformation", 0, 8),
    row<K, k32ext_FlushFileBuffers>("FlushFileBuffers", 0, 4),                // 1 arg
    row<K, &K::impl_SetEndOfFile>("SetEndOfFile", 0, 4),                      // 1 arg
    row<K, k32ext_GetFileTime>("GetFileTime", 0, 16),                         // 4 args
    row<K, k32ext_GetFileInformationByHandle>("GetFileInformationByHandle", 0, 8),  // 2 args
    row<K, &K::impl_FindFirstFileExW>("FindFirstFileExW", 0, 24),             // 6 args
    row<K, &K::impl_DeviceIoControl>("DeviceIoControl", 0, 32),               // 8 args
    row<K, k32ext_CreateIoCompletionPort>("CreateIoCompletionPort", 0, 16),   // 4 args
    row<K, &K::impl_PostQueuedCompletionStatus>("PostQueuedCompletionStatus", 0, 16),  // 4 args
    row<K, &K::impl_GetQueuedCompletionStatus>("GetQueuedCompletionStatus", 0, 20),    // 5 args
    row<K, &K::impl_GetQueuedCompletionStatusEx>("GetQueuedCompletionStatusEx", 0, 24),  // 6 args
    row<K, &K::impl_SetFileCompletionNotificationModes>("SetFileCompletionNotificationModes", 0, 8),  // 2 args
    row<K, &K::impl_FindResourceA>("FindResourceA", 0, 12),                   // 3 args
    row<K, &K::impl_LoadResource>("LoadResource", 0, 8),                      // 2 args
    row<K, &K::impl_LockResource>("LockResource", 0, 4),                      // 1 arg
    row<K, &K::impl_SizeofResource>("SizeofResource", 0, 8),                  // 2 args
    // LoadStringW -- Learn winuser.h; also exported from
    // api-ms-win-core-libraryloader (host kernel32). Missing export became
    // a fail-thunk returning 0xFFFFFFFF, which callers treat as a length.
    row<K, &K::impl_LoadStringW>("LoadStringW", 0, 16),
    row<K, &K::impl_FindResourceW>("FindResourceW", 0, 12),                   // 3 args
    row<K, &K::impl_GetPrivateProfileIntW>("GetPrivateProfileIntW", 0, 16),   // 4 args
    row<K, &K::impl_LoadLibraryExA>("LoadLibraryExA", 0, 12),                 // 3 args
    row<K, &K::impl_GetModuleHandleExA>("GetModuleHandleExA", 0, 12),         // 3 args
    row<K, &K::impl_GetModuleHandleExW>("GetModuleHandleExW", 0, 12),         // 3 args
    row<K, &K::impl_IsBadWritePtr>("IsBadWritePtr", 0, 8),                    // 2 args
    row<K, k32ext_IsBadReadPtr>("IsBadReadPtr", 0, 8),
    row<K, k32ext_IsBadCodePtr>("IsBadCodePtr", 0, 4),
    row<K, k32ext_IsBadStringPtrA>("IsBadStringPtrA", 0, 8),
    row<K, k32ext_IsBadStringPtrW>("IsBadStringPtrW", 0, 8),
    row<K, k32ext_VirtualLock>("VirtualLock", 0, 8),
    row<K, k32ext_VirtualUnlock>("VirtualUnlock", 0, 8),
    row<K, k32ext_SetVolumeLabelA>("SetVolumeLabelA", 0, 8),
    row<K, &K::impl_GlobalMemoryStatusEx>("GlobalMemoryStatusEx", 0, 4),      // 1 arg
    row<K, &K::impl_GetConsoleCP>("GetConsoleCP", 0, 0),                      // 0 args
    row<K, k32ext_ReadConsoleW>("ReadConsoleW", 0, 20),                       // 5 args
    row<K, &K::impl_SetConsoleCtrlHandler>("SetConsoleCtrlHandler", 0, 8),    // 2 args
    row<K, k32ext_SetStdHandle>("SetStdHandle", 0, 8),                        // 2 args
    row<K, &K::impl_GetCurrentDirectoryA>("GetCurrentDirectoryA", 0, 8),      // 2 args
    row<K, k32ext_RemoveDirectoryA>("RemoveDirectoryA", 0, 4),                // 1 arg
    row<K, &K::impl_GetDriveTypeW>("GetDriveTypeW", 0, 4),                    // 1 arg
    row<K, &K::impl_GetDiskFreeSpaceA>("GetDiskFreeSpaceA", 0, 20),           // 5 args
    row<K, k32ext_GetDiskFreeSpaceExW>("GetDiskFreeSpaceExW", 0, 16),         // 4 args
    row<K, &K::impl_GetTimeZoneInformation>("GetTimeZoneInformation", 0, 4),  // 1 arg
    row<K, &K::impl_GetDynamicTimeZoneInformation>("GetDynamicTimeZoneInformation", 0, 4),
    row<K, &K::impl_GetTimeZoneInformationForYear>("GetTimeZoneInformationForYear", 0, 12),
    row<K, &K::impl_LoadModule>("LoadModule", 0, 8),                          // 2 args
    // GetDateFormatA/W: kernel32/locale/nls_format.cpp (locale database).
    row<K, &K::impl_SystemTimeToTzSpecificLocalTime>("SystemTimeToTzSpecificLocalTime", 0, 12),  // 3 args
    // TzSpecificLocalTimeToSystemTime -- last registration wins over the
    // locale_string_registration stub (dll_registry merges ext after locale).
    row<K, &K::impl_TzSpecificLocalTimeToSystemTime>("TzSpecificLocalTimeToSystemTime", 0, 12),
    row<K, &K::impl_HeapQueryInformation>("HeapQueryInformation", 0, 20),     // 5 args
    // VerifyVersionInfoW/A (ptr + DWORD + DWORDLONG = 16 bytes)
    row<K, &K::impl_VerifyVersionInfoW>("VerifyVersionInfoW", 0, 16),
    row<K, &K::impl_VerifyVersionInfoA>("VerifyVersionInfoA", 0, 16),
    // VerSetConditionMask (ULONGLONG + DWORD + BYTE-as-DWORD = 16 bytes).
    // No early-out on a zero input mask: the very first call in a chain
    // passes ConditionMask=0, and it must still set the requested
    // condition bits rather than return 0.
    row<K, &K::impl_VerSetConditionMask>("VerSetConditionMask", 0, 16),
    row<K, &K::impl_GetLogicalProcessorInformationEx>("GetLogicalProcessorInformationEx", 0, 12),  // 3 args
};

}  // namespace

void append_handle_resource_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kHandleResourceExports, mgr);
}

} // namespace vitreo::winapi::kernel32
