// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_unwind_path.cpp
/// @brief Extended kernel32 export table, part 1 of 9: error mode, unwind helpers, file copy, paths.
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
#include "winapi/system/ntdll/thread/unwind64.hpp"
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

#include "winapi/core/export_table.hpp"

#include <cstdlib>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

void kernel32_RtlCaptureContext(Marshaler& m) {
    auto* cpu = m.cpu();
    u64 ret_addr = 0;
    if (cpu != nullptr) {
        auto ret_addr_result = m.read_u64(cpu->gpr.rsp);
        if (ret_addr_result.is_ok()) {
            ret_addr = ret_addr_result.value();
        }
    }
    VITREO_TRACE(
        "[kernel32_ext] RtlCaptureContext(ctx=0x%llx, thunk_rip=0x%llx, ret=0x%llx)\n",
        static_cast<unsigned long long>(m.arg_ptr(0)),
        static_cast<unsigned long long>(cpu != nullptr ? cpu->rip : 0),
        static_cast<unsigned long long>(ret_addr));
    write_context64(m, m.arg_ptr(0));
    m.set_return(0);
}

void kernel32_RtlLookupFunctionEntry(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr control_pc = static_cast<GuestAddr>(m.arg(0));
    GuestAddr image_base_out = m.arg_ptr(1);
    GuestAddr image_base = 0;
    GuestAddr runtime_function = 0;

    if (mgr.module_manager() != nullptr) {
        runtime_function = mgr.module_manager()->lookup_runtime_function_entry(
            control_pc, &image_base);
    }

    if (image_base_out != 0) {
        (void)mgr.memory().write_u64(image_base_out, image_base);
    }
    VITREO_TRACE(
        "[kernel32_ext] RtlLookupFunctionEntry(pc=0x%llx) -> func=0x%llx image_base=0x%llx\n",
        static_cast<unsigned long long>(control_pc),
        static_cast<unsigned long long>(runtime_function),
        static_cast<unsigned long long>(image_base));
    m.set_return(runtime_function);
}

void kernel32_RtlVirtualUnwind(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr handler_data = m.arg_ptr(5);
    GuestAddr establisher_frame = m.arg_ptr(6);
    GuestAddr exception_handler = 0;
    VITREO_TRACE(
        "[kernel32_ext] RtlVirtualUnwind(handler_type=0x%llx, image_base=0x%llx, control_pc=0x%llx, func=0x%llx, ctx=0x%llx)\n",
        static_cast<unsigned long long>(m.arg(0)),
        static_cast<unsigned long long>(m.arg(1)),
        static_cast<unsigned long long>(m.arg(2)),
        static_cast<unsigned long long>(m.arg(3)),
        static_cast<unsigned long long>(m.arg(4)));

    const bool ok = unwind_context64(
        m,
        mgr.module_manager(),
        m.arg_ptr(1),
        m.arg_ptr(2),
        m.arg_ptr(3),
        m.arg_ptr(4),
        handler_data,
        establisher_frame,
        &exception_handler,
        // HandlerType: only a handler of the requested kind is
        // returned (UNW_FLAG_NHANDLER asks for none).
        static_cast<u32>(m.arg(0)),
        // ContextPointers (PKNONVOLATILE_CONTEXT_POINTERS, optional).
        m.arg_ptr(7));

    if (!ok) {
        if (handler_data != 0) {
            (void)m.write_u64(handler_data, 0);
        }
        if (establisher_frame != 0 && m.has_cpu()) {
            (void)m.write_u64(establisher_frame, m.cpu()->gpr.rsp);
        }
        exception_handler = 0;
    }
    m.set_return(exception_handler);
}

void kernel32_RtlPcToFileHeader(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr base = 0;
    if (mgr.module_manager() != nullptr) {
        const auto found = mgr.module_manager()->module_for_address(
            static_cast<GuestAddr>(m.arg(0)));
        if (found.info != nullptr) {
            base = found.info->base_address;
        }
    }
    GuestAddr base_out = m.arg_ptr(1);
    if (base_out != 0) {
        (void)mgr.memory().write_u64(base_out, base);
    }
    m.set_return(base);
}

void kernel32_RtlUnwindEx(Marshaler& m, Kernel32ExtManager& mgr) {
    rtl_unwind_export64(m, mgr.module_manager(), mgr.process_manager(),
                        /*is_ex=*/true);
}

// BOOL IsProcessCritical(HANDLE hProcess, PBOOL Critical)
void kernel32_IsProcessCritical(Marshaler& m, Kernel32ExtManager& mgr) { mgr.impl_IsProcessCritical(m); }
void kernel32_GetExitCodeProcess(Marshaler& m, Kernel32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    mgr.impl_GetExitCodeProcess(m); }

void kernel32_GetFullPathNameW(Marshaler& m, Kernel32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_NAME); m.set_return(0); return; }
    mgr.impl_GetFullPathNameW(m);
}

void kernel32_SetCurrentDirectoryW(Marshaler& m, Kernel32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
    mgr.impl_SetCurrentDirectoryW(m); }

// The slice in registration order (thunk addresses follow it).
constexpr ExportRow<Kernel32ExtManager> kUnwindPathExports[] = {
    // SetErrorMode (1 arg, stdcall_bytes=4)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetErrorMode>("SetErrorMode", 0, 4),

    // CompareFileTime (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CompareFileTime>("CompareFileTime", 0, 8),

    // RtlCaptureContext (1 arg, x64)
    row<Kernel32ExtManager, kernel32_RtlCaptureContext>("RtlCaptureContext", 0, 4),  // stdcall on x86

    // RtlLookupFunctionEntry (3 args, x64)
    row<Kernel32ExtManager, kernel32_RtlLookupFunctionEntry>("RtlLookupFunctionEntry", 0, 0),

    // RtlVirtualUnwind (8 args, x64)
    row<Kernel32ExtManager, kernel32_RtlVirtualUnwind>("RtlVirtualUnwind", 0, 0),

    // RtlPcToFileHeader (2 args, x64) -- Microsoft Learn winnt.h: return the
    // base of the mapped image that contains PcValue, or NULL if none does.
    // Always returning the process EXE made x64 MSVC throws from a DLL
    // publish the wrong ExceptionInformation[3] image base, so every
    // personality ContinueSearch'd.
    row<Kernel32ExtManager, kernel32_RtlPcToFileHeader>("RtlPcToFileHeader", 0, 0),

    // RtlUnwindEx (6 args, x64): the one x64 unwinder, shared with ntdll's
    // export and kernel32!RtlUnwind (kernel32/thread/unwind64.cpp).
    row<Kernel32ExtManager, kernel32_RtlUnwindEx>("RtlUnwindEx", 0, 0),

    // CopyFileW (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFileA>("CopyFileA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFileW>("CopyFileW", 0, 12),
    // BOOL CopyFileEx(LPCTSTR, LPCTSTR, LPPROGRESS_ROUTINE, LPVOID, LPBOOL, DWORD)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFileExA>("CopyFileExA", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFileExW>("CopyFileExW", 0, 24),
    // CopyFileTransactedW (7 args, stdcall_bytes=28)
    // BOOL CopyFileTransactedW(LPCWSTR, LPCWSTR, LPPROGRESS_ROUTINE, LPVOID,
    //   LPBOOL pbCancel, DWORD dwCopyFlags, HANDLE hTransaction)
    // Prefix-compatible with CopyFileExW; transaction handle ignored.
    // (Moved here with CopyFileExW; behaviour unchanged.)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFileExW>("CopyFileTransactedW", 0, 28),
    // HRESULT CopyFile2(PCWSTR, PCWSTR, COPYFILE2_EXTENDED_PARAMETERS*)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CopyFile2>("CopyFile2", 0, 12),

    // CreateProcessW (10 args, stdcall_bytes=40)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateProcessW>("CreateProcessW", 0, 40),

    // ExpandEnvironmentStringsA (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ExpandEnvironmentStringsA>("ExpandEnvironmentStringsA", 0, 12),

    // ExpandEnvironmentStringsW (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ExpandEnvironmentStringsW>("ExpandEnvironmentStringsW", 0, 12),

    // GetDiskFreeSpaceW (5 args, stdcall_bytes=20)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetDiskFreeSpaceW>("GetDiskFreeSpaceW", 0, 20),

    // GetExitCodeProcess (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, kernel32_GetExitCodeProcess>("GetExitCodeProcess", 0, 8),
    row<Kernel32ExtManager, kernel32_IsProcessCritical>("IsProcessCritical", 0, 8),

    // GetFullPathNameW (4 args, stdcall_bytes=16)
    row<Kernel32ExtManager, kernel32_GetFullPathNameW>("GetFullPathNameW", 0, 16),

    // GetProfileStringA/W (5 args, stdcall_bytes=20)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProfileStringA>("GetProfileStringA", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProfileStringW>("GetProfileStringW", 0, 20),

    // GetPrivateProfileStringW (6 args, stdcall_bytes=24)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileStringW>("GetPrivateProfileStringW", 0, 24),

    // GetShortPathNameW (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetShortPathNameW>("GetShortPathNameW", 0, 12),

    // GetShortPathNameA (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetShortPathNameA>("GetShortPathNameA", 0, 12),

    // GetTempFileNameW (4 args, stdcall_bytes=16)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetTempFileNameW>("GetTempFileNameW", 0, 16),

    // GetTempPathW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetTempPathW>("GetTempPathW", 0, 8),

    // GetWindowsDirectoryW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetWindowsDirectoryW>("GetWindowsDirectoryW", 0, 8),

    // GetSystemWindowsDirectoryW / ...A (2 args, stdcall_bytes=8)
    //
    // Learn (GetSystemWindowsDirectory): this returns the *shared* Windows
    // directory on a multi-user Terminal Services system; "on a system that is
    // not running Terminal Services, this is the same as GetWindowsDirectory",
    // which is the only shape a capsule has. Same signature, same answer.
    //
    // Leaving it unimplemented is not benign. The missing-export stub answers
    // 0xFFFFFFFF, which a caller reads as a returned character count and then
    // uses to index or copy from an untouched buffer.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetWindowsDirectoryW>("GetSystemWindowsDirectoryW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetWindowsDirectoryA>("GetSystemWindowsDirectoryA", 0, 8),

    // GetSystemWow64DirectoryW/A (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetSystemWow64DirectoryW>("GetSystemWow64DirectoryW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetSystemWow64DirectoryA>("GetSystemWow64DirectoryA", 0, 8),

    // MoveFileW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_MoveFileW>("MoveFileW", 0, 8),

    // MoveFileA (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_MoveFileA>("MoveFileA", 0, 8),

    // MulDiv (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_MulDiv>("MulDiv", 0, 12),

    // RemoveDirectoryW (1 arg, stdcall_bytes=4)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_RemoveDirectoryW>("RemoveDirectoryW", 0, 4),

    // RemoveDirectoryTransactedW (2 args, stdcall_bytes=8)
    // BOOL RemoveDirectoryTransactedW(LPCWSTR lpPathName, HANDLE hTransaction)
    // Prefix-compatible with RemoveDirectoryW; transaction ignored.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_RemoveDirectoryW>("RemoveDirectoryTransactedW", 0, 8),

    // FindFirstFileTransactedW (7 args, stdcall_bytes=28)
    // HANDLE FindFirstFileTransactedW(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID,
    //   FINDEX_SEARCH_OPS, LPVOID, DWORD dwAdditionalFlags, HANDLE hTransaction)
    // Prefix-compatible with FindFirstFileExW.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstFileExW>("FindFirstFileTransactedW", 0, 28),

    // SearchPathW (6 args, stdcall_bytes=24)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SearchPathW>("SearchPathW", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SearchPathA>("SearchPathA", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetSearchPathMode>("SetSearchPathMode", 0, 4),

    // GetCurrentDirectoryW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetCurrentDirectoryW>("GetCurrentDirectoryW", 0, 8),

    // SetCurrentDirectoryW (1 arg, stdcall_bytes=4)
    row<Kernel32ExtManager, kernel32_SetCurrentDirectoryW>("SetCurrentDirectoryW", 0, 4),

    // SetCurrentDirectoryA (1 arg, stdcall_bytes=4)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetCurrentDirectoryA>("SetCurrentDirectoryA", 0, 4),

    // WritePrivateProfileStringW (4 args, stdcall_bytes=16)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WritePrivateProfileStringW>("WritePrivateProfileStringW", 0, 16),

    // lstrcmpW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrcmpW>("lstrcmpW", 0, 8),

    // lstrcmpiA (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrcmpiA>("lstrcmpiA", 0, 8),

    // lstrcmpiW (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrcmpiW>("lstrcmpiW", 0, 8),

    // lstrcpyA (2 args, stdcall_bytes=8)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrcpyA>("lstrcpyA", 0, 8),

    // lstrcpynW (3 args, stdcall_bytes=12)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrcpynW>("lstrcpynW", 0, 12),

    // lstrlenA (1 arg, stdcall_bytes=4)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrlenA>("lstrlenA", 0, 4),
    // Win9x GetProcAddress("lstrlen") -- undecorated alias of lstrlenA.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_lstrlenA>("lstrlen", 0, 4),
};

}  // namespace

void append_unwind_path_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kUnwindPathExports, mgr);
}

} // namespace vitreo::winapi::kernel32
