// SPDX-License-Identifier: LGPL-2.1-only

/// @file system_queries.cpp
/// @brief GetSystemDirectoryW, GetVersion and GetStartupInfoA.
///
/// FileOpsManager's fixed-answer system and startup queries.

#include "winapi/kernel32/filesystem/file_ops.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "ipc/ipc_gate.hpp"

#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// System Queries
// =============================================================================

void FileOpsManager::impl_GetSystemDirectoryW(Marshaler& m) {
    // UINT GetSystemDirectoryW(LPWSTR lpBuffer, UINT uSize)
    // Learn: if uSize is too small, return required size (incl. NUL) and do not
    // treat a truncated write as success (Windows leaves the buffer untouched).
    GuestAddr buffer = m.arg_ptr(0);
    u32 size         = static_cast<u32>(m.arg(1));

    // "C:\Windows\System32" is 19 chars + null
    static constexpr const char* SYS_DIR = "C:\\Windows\\System32";
    static constexpr u32 SYS_DIR_LEN = 19;

    if (size == 0 || buffer == 0 || size <= SYS_DIR_LEN) {
        m.set_return(SYS_DIR_LEN + 1);
        return;
    }

    for (u32 i = 0; i < SYS_DIR_LEN; ++i) {
        (void)m_memory.write_u16(buffer + i * 2,
                                 static_cast<u16>(SYS_DIR[i]));
    }
    (void)m_memory.write_u16(buffer + SYS_DIR_LEN * 2, 0);
    m.set_return(SYS_DIR_LEN);
}

void FileOpsManager::impl_GetVersion(Marshaler& m) {
    // DWORD GetVersion(void)
    // Returns: LOBYTE(LOWORD) = major, HIBYTE(LOWORD) = minor, HIWORD = build
    // Keep consistent with GetVersionExW (sysinfo.cpp) and modern Windows expectations.
    // Windows 10: major=10, minor=0, build=19041
    // Packed: (19041 << 16) | (0 << 8) | 10 = 0x4A61000A
    constexpr u32 version = (19041u << 16) | (0u << 8) | 10u;
    m.set_return(version);
}

void FileOpsManager::impl_GetStartupInfoA(Marshaler& m) {
    // void GetStartupInfoA(LPSTARTUPINFOA lpStartupInfo)
    // STARTUPINFOA is 68 bytes on x86 and 104 bytes on x64; its trailing
    // pointer-width fields (lpReserved2, hStdInput/Output/Error) must be
    // covered or the guest CRT reads stack garbage from them.
    // Same structure and contents as GetStartupInfoW (the A/W layouts are
    // identical): the creator's dwFlags, wShowWindow, geometry and, with
    // STARTF_USESTDHANDLES, the std handles.
    GuestAddr si_ptr = m.arg_ptr(0);
    if (si_ptr == 0) return;
    write_guest_startup_info(m_memory, si_ptr, m.cpu_is_64bit());
}

} // namespace vitreo::winapi::kernel32
