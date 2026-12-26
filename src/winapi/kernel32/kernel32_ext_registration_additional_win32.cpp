// SPDX-License-Identifier: LGPL-2.1-only

/// @file kernel32_ext_registration_additional_win32.cpp
/// @brief Extended kernel32 export table, part 6 of 9: additional Win32 stubs.
///
/// A contiguous slice of the table that create_kernel32_ext_thunks builds
/// (see kernel32_ext_registration.cpp). The slice boundaries follow the
/// table's registration order, which matters: a name registered
/// twice resolves last-wins, and thunk addresses are assigned in
/// registration order. Do not reorder entries or call the parts out of
/// order.

#include "winapi/kernel32/system/sysinfo.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "capsule/vfs/path_encoding.hpp"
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
#include "vitreo/case_fold.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <unistd.h>

namespace vitreo::winapi::inline kernel32 {

namespace {

void kernel32_GetProcessId(Marshaler& m, Kernel32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    mgr.impl_GetProcessId(m);
}

// BOOL DnsHostnameToComputerNameW(LPCWSTR Hostname, LPWSTR ComputerName,
//                                 LPDWORD nSize)
// The NetBIOS form of a DNS host name: the label before the first dot,
// upper-cased (Unicode upcase: "\u00fcber.de" -> "\u00dcBER"), cut to
// MAX_COMPUTERNAME_LENGTH (15) units; other characters pass unchanged.
// NULL, empty or dot-first names are ERROR_INVALID_COMPUTERNAME with
// *nSize untouched; a buffer that cannot hold the name and its NUL is
// ERROR_MORE_DATA with *nSize = the name's length (not +1), buffer
// untouched; success stores the length (dnsw rows).
void kernel32_DnsHostnameToComputerNameW(Marshaler& m) {
    const GuestAddr host = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const GuestAddr size_ptr = m.arg_ptr(2);
    std::vector<u16> name;
    if (host != 0) {
        for (u32 i = 0;; ++i) {
            auto ch = m.memory().read_u16(host + i * 2u);
            if (ch.is_err() || ch.value() == 0 || ch.value() == u'.') break;
            if (name.size() < 15) name.push_back(rtl_upcase(ch.value()));
        }
    }
    if (name.empty()) {
        constexpr u32 kErrorInvalidComputerName = 1210;  // winerror.h
        set_last_error(kErrorInvalidComputerName);
        m.set_return(0);
        return;
    }
    auto size = m.memory().read_u32(size_ptr);
    if (size.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const u32 len = static_cast<u32>(name.size());
    if (size.value() <= len) {
        (void)m.memory().write_u32(size_ptr, len);
        set_last_error(error_codes::ERROR_MORE_DATA);
        m.set_return(0);
        return;
    }
    for (u32 i = 0; i < len; ++i) (void)m.memory().write_u16(out + i * 2u, name[i]);
    (void)m.memory().write_u16(out + len * 2u, 0);
    (void)m.memory().write_u32(size_ptr, len);
    m.set_return(1);
}

// BOOL DnsHostnameToComputerNameA: the W conversion through the ANSI code
// page. A buffer too small for the result gets nSize-1 bytes of it and a
// NUL, ERROR_MORE_DATA, and *nSize is left as passed (dnsa rows).
void kernel32_DnsHostnameToComputerNameA(Marshaler& m) {
    const GuestAddr host = m.arg_ptr(0);
    const GuestAddr out = m.arg_ptr(1);
    const GuestAddr size_ptr = m.arg_ptr(2);
    std::vector<u16> name;
    if (host != 0) {
        auto ansi = m.read_ansi_string(host);
        if (ansi.is_ok()) {
            for (u16 c : utf8_to_utf16(capsule::ansi_to_utf8(ansi.value()))) {
                if (c == 0 || c == u'.') break;
                if (name.size() < 15) name.push_back(rtl_upcase(c));
            }
        }
    }
    if (name.empty()) {
        constexpr u32 kErrorInvalidComputerName = 1210;  // winerror.h
        set_last_error(kErrorInvalidComputerName);
        m.set_return(0);
        return;
    }
    auto size = m.memory().read_u32(size_ptr);
    if (size.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    const std::string bytes =
        utf8_to_acp(utf16_to_utf8(name.data(), static_cast<int>(name.size())));
    const u32 len = static_cast<u32>(bytes.size());
    if (size.value() <= len) {
        if (size.value() > 0) {
            const u32 n = size.value() - 1;
            for (u32 i = 0; i < n; ++i) {
                (void)m.memory().write_u8(out + i, static_cast<u8>(bytes[i]));
            }
            (void)m.memory().write_u8(out + n, 0);
        }
        set_last_error(error_codes::ERROR_MORE_DATA);
        m.set_return(0);
        return;
    }
    for (u32 i = 0; i < len; ++i) (void)m.memory().write_u8(out + i, static_cast<u8>(bytes[i]));
    (void)m.memory().write_u8(out + len, 0);
    (void)m.memory().write_u32(size_ptr, len);
    m.set_return(1);
}

// BOOL GetComputerNameExA(COMPUTER_NAME_FORMAT, LPSTR, LPDWORD): the
// contract lives beside GetComputerName in system/sysinfo.cpp.
void kernel32_GetComputerNameExA(Marshaler& m, Kernel32ExtManager& mgr) {
    (void)mgr;
    const u32 name_type = static_cast<u32>(m.arg(0));
    get_computer_name_ex(m, name_type, m.arg_ptr(1), m.arg_ptr(2), false);
}

// PTP_POOL CreateThreadpool(PVOID reserved) -- an opaque pool handle.
// Work objects accept initialized/default environs (Pool→Vitreo pool);
// CleanupGroup still refused. Pool create/close and
// min/max are no-ops beyond handle lifetime so IAT fail-thunks (0xFFFFFFFF)
// are not left as fake PTP_POOL values.
void kernel32_CreateThreadpool(Marshaler& m) {
    (void)m.arg(0);
    static std::atomic<u32> next_pool{0x7C000004};
    const u32 pool = next_pool.fetch_add(4, std::memory_order_relaxed);
    m.set_return(pool);
}

void kernel32_CloseThreadpool(Marshaler& m) {
    (void)m.arg(0);
}

void kernel32_SetThreadpoolThreadMinimum(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
    m.set_return(1);
}

void kernel32_SetThreadpoolThreadMaximum(Marshaler& m) {
    (void)m.arg(0);
    (void)m.arg(1);
}

void kernel32_FlushProcessWriteBuffers(Marshaler& m) {
    // Learn: FlushProcessWriteBuffers -- a process-wide barrier across
    // every thread of the process (see flush_process_write_buffers).
    (void)m;
    (void)flush_process_write_buffers();
}

void kernel32_CancelIoEx(Marshaler& m, Kernel32ExtManager& mgr) {
    if (m.arg(0) == 0) { set_last_error(error_codes::ERROR_INVALID_HANDLE); m.set_return(0); return; }
    mgr.impl_CancelIoEx(m);
}

void kernel32_EnumResourceTypesA(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.enum_resource_types_impl(m, false, false);
}

void kernel32_EnumResourceTypesW(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.enum_resource_types_impl(m, true, false);
}

void kernel32_EnumResourceTypesExA(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.enum_resource_types_impl(m, false, true);
}

void kernel32_EnumResourceTypesExW(Marshaler& m, Kernel32ExtManager& mgr) {
    mgr.enum_resource_types_impl(m, true, true);
}

// GetLongPathNameW(lpszShortPath, lpszLongPath, cchBuffer) -> DWORD
// Stub: just copy input to output (we don't shorten paths anyway).
void kernel32_GetLongPathNameW(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr in_p  = m.arg_ptr(0);
    GuestAddr out_p = m.arg_ptr(1);
    u32 cch         = static_cast<u32>(m.arg(2));
    if (in_p == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
    // Walk wide-char input to count length without conversion churn.
    u32 len = 0;
    while (true) {
        auto r = m.read_u16(in_p + len*2);
        if (!r.is_ok()) { set_last_error(error_codes::ERROR_PATH_NOT_FOUND); m.set_return(0); return; }
        if (r.value() == 0) break;
        ++len;
        if (len > 0x8000) { set_last_error(error_codes::ERROR_BUFFER_OVERFLOW); m.set_return(0); return; }
    }
    // GetLongPathName resolves an EXISTING path. A path that is not
    // there fails with ERROR_PATH_NOT_FOUND rather than echoing the
    // input back: callers use it to canonicalise a path they are
    // about to open, and a fabricated success sends them on to a
    // second failure carrying a misleading error.
    {
        std::string probe;
        probe.reserve(len);
        for (u32 i = 0; i < len; ++i) {
            const u16 ch = m.read_u16(in_p + i * 2).value_or(0);
            probe.push_back(ch < 0x80 ? static_cast<char>(ch) : '?');
        }
        if (mgr.vfs().stat(probe).is_err()) {
            set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
            m.set_return(0);
            return;
        }
    }
    u32 need = len + 1; // includes NUL
    if (out_p == 0 || cch < need) {
        m.set_return(static_cast<u64>(need));
        return;
    }
    for (u32 i = 0; i < len; ++i) {
        auto r = m.read_u16(in_p + i*2);
        (void)m.write_u16(out_p + i*2, r.is_ok() ? r.value() : 0);
    }
    (void)m.write_u16(out_p + len*2, 0);
    m.set_return(static_cast<u64>(len));
}

// GetLongPathNameA(lpszShortPath, lpszLongPath, cchBuffer) -> DWORD
// ANSI twin of GetLongPathNameW above: the capsule VFS does not generate
// 8.3 aliases, so the long form of a path is the path itself.
void kernel32_GetLongPathNameA(Marshaler& m, Kernel32ExtManager& mgr) {
    GuestAddr in_p  = m.arg_ptr(0);
    GuestAddr out_p = m.arg_ptr(1);
    u32 cch         = static_cast<u32>(m.arg(2));
    if (in_p == 0) { set_last_error(error_codes::ERROR_INVALID_PARAMETER); m.set_return(0); return; }
    u32 len = 0;
    while (true) {
        auto r = m.read_u8(in_p + len);
        if (!r.is_ok()) { set_last_error(error_codes::ERROR_PATH_NOT_FOUND); m.set_return(0); return; }
        if (r.value() == 0) break;
        ++len;
        if (len > 0x8000) { set_last_error(error_codes::ERROR_BUFFER_OVERFLOW); m.set_return(0); return; }
    }
    // GetLongPathName resolves an EXISTING path. A path that is not
    // there fails with ERROR_PATH_NOT_FOUND rather than echoing the
    // input back: callers use it to canonicalise a path they are
    // about to open, and a fabricated success sends them on to a
    // second failure carrying a misleading error.
    {
        std::string probe;
        probe.reserve(len);
        for (u32 i = 0; i < len; ++i) {
            probe.push_back(
                static_cast<char>(m.read_u8(in_p + i).value_or(0)));
        }
        if (mgr.vfs().stat(probe).is_err()) {
            set_last_error(error_codes::ERROR_PATH_NOT_FOUND);
            m.set_return(0);
            return;
        }
    }
    u32 need = len + 1; // includes NUL
    if (out_p == 0 || cch < need) {
        m.set_return(static_cast<u64>(need));
        return;
    }
    for (u32 i = 0; i < len; ++i) {
        auto r = m.read_u8(in_p + i);
        (void)m.write_u8(out_p + i, r.is_ok() ? r.value() : 0);
    }
    (void)m.write_u8(out_p + len, 0);
    m.set_return(static_cast<u64>(len));
}

// -----------------------------------------------------------------------------
// Additional Win32 stubs, in registration order.
// -----------------------------------------------------------------------------
constexpr ExportRow<Kernel32ExtManager> kAdditionalWin32Exports[] = {
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_InitializeConditionVariable>("InitializeConditionVariable", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WakeConditionVariable>("WakeConditionVariable", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FreeLibraryAndExitThread>("FreeLibraryAndExitThread", 0, 8),
    row<Kernel32ExtManager, kernel32_GetProcessId>("GetProcessId", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateProcessA>("CreateProcessA", 0, 40),
    // lpSemaphoreAttributes is optional; see CreateSemaphoreW above.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateSemaphoreA>("CreateSemaphoreA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetDriveTypeA>("GetDriveTypeA", 0, 4),
    // Real Windows treats NULL lpDirectoryName as the root of the
    // current drive and returns TRUE.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetDiskFreeSpaceExA>("GetDiskFreeSpaceExA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumeInformationA>("GetVolumeInformationA", 0, 32),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetLogicalDriveStringsA>("GetLogicalDriveStringsA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumePathNameA>("GetVolumePathNameA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumePathNameW>("GetVolumePathNameW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumeNameForVolumeMountPointW>("GetVolumeNameForVolumeMountPointW", 0, 12),
    // MoveFileExA lives with MoveFileExW in file_ops (one implementation).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileStringA>("GetPrivateProfileStringA", 0, 24),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileSectionA>("GetPrivateProfileSectionA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WritePrivateProfileSectionA>("WritePrivateProfileSectionA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileSectionNamesA>("GetPrivateProfileSectionNamesA", 0, 12),
    // The rest of the INI profile family. stdcall bytes from the SDK import
    // library (um/x86/kernel32.lib: _GetPrivateProfileStructA@20, ...).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileSectionW>("GetPrivateProfileSectionW", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileSectionNamesW>("GetPrivateProfileSectionNamesW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WritePrivateProfileSectionW>("WritePrivateProfileSectionW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileStructA>("GetPrivateProfileStructA", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetPrivateProfileStructW>("GetPrivateProfileStructW", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WritePrivateProfileStructA>("WritePrivateProfileStructA", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WritePrivateProfileStructW>("WritePrivateProfileStructW", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProfileSectionA>("GetProfileSectionA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetProfileSectionW>("GetProfileSectionW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WriteProfileSectionA>("WriteProfileSectionA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WriteProfileSectionW>("WriteProfileSectionW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WriteProfileStringA>("WriteProfileStringA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WriteProfileStringW>("WriteProfileStringW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleFileNameExA>("K32GetModuleFileNameExA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_WTSGetActiveConsoleSessionId>("WTSGetActiveConsoleSessionId", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetComputerNameExW>("GetComputerNameExW", 0, 12),
    row<Kernel32ExtManager, kernel32_DnsHostnameToComputerNameW>("DnsHostnameToComputerNameW", 0, 12),
    row<Kernel32ExtManager, kernel32_DnsHostnameToComputerNameA>("DnsHostnameToComputerNameA", 0, 12),
    row<Kernel32ExtManager, kernel32_GetComputerNameExA>("GetComputerNameExA", 0, 12),
    // BOOL IsProcessInJob(HANDLE, HANDLE, PBOOL)
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_IsProcessInJob>("IsProcessInJob", 0, 12),
    row<Kernel32ExtManager, kernel32_CreateThreadpool>("CreateThreadpool", 0, 4),
    row<Kernel32ExtManager, kernel32_CloseThreadpool>("CloseThreadpool", 0, 4),
    row<Kernel32ExtManager, kernel32_SetThreadpoolThreadMinimum>("SetThreadpoolThreadMinimum", 0, 8),
    row<Kernel32ExtManager, kernel32_SetThreadpoolThreadMaximum>("SetThreadpoolThreadMaximum", 0, 8),
    // Thread-pool timers, waits and callback-instance functions are
    // implemented with the work objects (thread/threadpool.cpp).
    row<Kernel32ExtManager, kernel32_FlushProcessWriteBuffers>("FlushProcessWriteBuffers", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadExecutionState>("SetThreadExecutionState", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetProcessShutdownParameters>("SetProcessShutdownParameters", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_SetThreadErrorMode>("SetThreadErrorMode", 0, 8),
    // GetThreadErrorMode (0 args) / GetErrorMode (0 args): the read halves of
    // the error-mode pair. .NET's DisableMediaInsertionPrompt (used by every
    // managed file-attribute query) pairs Set/GetThreadErrorMode.
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetThreadErrorMode>("GetThreadErrorMode", 0, 0),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetErrorMode>("GetErrorMode", 0, 0),
    row<Kernel32ExtManager, kernel32_CancelIoEx>("CancelIoEx", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetSystemPowerStatus>("GetSystemPowerStatus", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AttachConsole>("AttachConsole", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GenerateConsoleCtrlEvent>("GenerateConsoleCtrlEvent", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DebugActiveProcess>("DebugActiveProcess", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_DebugActiveProcessStop>("DebugActiveProcessStop", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Module32First>("Module32First", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_Module32Next>("Module32Next", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetBinaryTypeW>("GetBinaryTypeW", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetBinaryTypeA>("GetBinaryTypeA", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateHardLinkA>("CreateHardLinkA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_CreateHardLinkW>("CreateHardLinkW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_ReadDirectoryChangesW>("ReadDirectoryChangesW", 0, 32),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstChangeNotificationA>("FindFirstChangeNotificationA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindFirstChangeNotificationW>("FindFirstChangeNotificationW", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindNextChangeNotification>("FindNextChangeNotification", 0, 4),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_FindCloseChangeNotification>("FindCloseChangeNotification", 0, 4),
    row<Kernel32ExtManager, kernel32_EnumResourceTypesA>("EnumResourceTypesA", 0, 12),
    row<Kernel32ExtManager, kernel32_EnumResourceTypesW>("EnumResourceTypesW", 0, 12),
    row<Kernel32ExtManager, kernel32_EnumResourceTypesExA>("EnumResourceTypesExA", 0, 20),
    row<Kernel32ExtManager, kernel32_EnumResourceTypesExW>("EnumResourceTypesExW", 0, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_EnumResourceNamesW>("EnumResourceNamesW", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_EnumResourceNamesA>("EnumResourceNamesA", 0, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_AddVectoredExceptionHandler>("AddVectoredExceptionHandler", 0, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_RemoveVectoredExceptionHandler>("RemoveVectoredExceptionHandler", 0, 4),
    row<Kernel32ExtManager, kernel32_GetLongPathNameW>("GetLongPathNameW", 0, 12),
    row<Kernel32ExtManager, kernel32_GetLongPathNameA>("GetLongPathNameA", 0, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_GetVolumePathNamesForVolumeNameW>("GetVolumePathNamesForVolumeNameW", 0, 16),
};

}  // namespace

void append_additional_win32_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kAdditionalWin32Exports, mgr);
}

} // namespace vitreo::winapi::kernel32
