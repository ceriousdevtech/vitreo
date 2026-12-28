// SPDX-License-Identifier: LGPL-2.1-only
/// @file psapi.cpp
/// @brief Implementation of PSAPI.dll API functions

#include "psapi.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nt_query_virtual_memory.hpp"
#include "winapi/system/ntdll/vm/memory.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include <mach/mach.h>
#include <mach/task_info.h>

namespace vitreo::winapi::inline psapi {

// =============================================================================
// Constants
// =============================================================================

// =============================================================================
// PsapiManager Implementation
// =============================================================================

// =============================================================================
// Win32 Thunk Implementations
// =============================================================================

// =============================================================================
// Export Table Factory
// =============================================================================

void PsapiManager::get_mapped_file_name(Marshaler& m, bool wide) {
    const u64 process = m.arg(0);
    const GuestAddr address = m.arg_ptr(1), output = m.arg_ptr(2);
    const u32 capacity = static_cast<u32>(m.arg(3));
    if (process != ~u64{0} && process != 0xffffffffu) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    if (!output || !capacity) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    std::string path = m_mapped_path ? m_mapped_path(address) : std::string{};
    if (path.empty()) {
        // A view of a section without a file (unmap_loaded_image_probe).
        MemoryBasicInformation info{};
        const auto& memory = ntdll::query_virtual_memory_host();
        const u64 maximum = m.cpu_is_64bit() ? 0x00007FFF'FFFEFFFFull : 0xFFFF'FFFFull;
        const bool mapped = memory.basic && memory.basic(address, info, maximum) != 0 &&
                            info.type == MEM_MAPPED;
        set_last_error(mapped ? error_codes::ERROR_FILE_INVALID
                              : error_codes::ERROR_FILE_NOT_FOUND);
        m.set_return(0);
        return;
    }
    // The resolver reports the NT device path QueryDosDevice maps back
    // (win32_to_nt_device_path); anything else has no device to name.
    if (!path.starts_with("\\Device\\")) {
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);
        m.set_return(0);
        return;
    }
    const auto text = utf8_to_utf16(path);
    if (!wide) path = utf8_to_acp(path);
    const usize length = wide ? text.size() : path.size();
    const usize count = std::min<usize>(length, capacity - 1);
    bool ok = true;
    for (usize i=0; i<count && ok; ++i) {
        ok = wide ? m.memory().write_u16(output + i*2, text[i]).is_ok()
                  : m.memory().write_u8(output + i, static_cast<u8>(path[i])).is_ok();
    }
    ok = ok && (wide ? m.memory().write_u16(output + count*2, 0).is_ok()
                     : m.memory().write_u8(output + count, 0).is_ok());
    if (!ok) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
    } else if (length >= capacity) {
        set_last_error(error_codes::ERROR_INSUFFICIENT_BUFFER);
        m.set_return(capacity);
    } else m.set_return(length);
}

namespace {

void psapi_GetMappedFileNameW(Marshaler& m, PsapiManager& mgr) { mgr.get_mapped_file_name(m, true); }
void psapi_GetMappedFileNameA(Marshaler& m, PsapiManager& mgr) { mgr.get_mapped_file_name(m, false); }
void psapi_GetProcessImageFileNameA(Marshaler& m, Kernel32ExtManager& k32) { k32.impl_K32GetProcessImageFileName(m, false); }
void psapi_GetProcessImageFileNameW(Marshaler& m, Kernel32ExtManager& k32) { k32.impl_K32GetProcessImageFileName(m, true); }
void psapi_EnumPageFilesW(Marshaler& m, Kernel32ExtManager& k32) { k32.impl_K32EnumPageFiles(m, true); }
void psapi_EnumPageFilesA(Marshaler& m, Kernel32ExtManager& k32) { k32.impl_K32EnumPageFiles(m, false); }

// Ordinals from the Windows 10/11 psapi.dll export table (identical in
// System32 and SysWOW64; the NT4/2000 numbering differs).
constexpr ExportRow<PsapiManager> kPsapiMappedFileExports[] = {
    row<PsapiManager, psapi_GetMappedFileNameW>("GetMappedFileNameW", 13, 16),
    row<PsapiManager, psapi_GetMappedFileNameA>("GetMappedFileNameA", 12, 16),
};

constexpr ExportRow<Kernel32ExtManager> kPsapiK32Exports[] = {
    // GetProcessImageFileNameA/W forward to kernel32's K32 functions.
    row<Kernel32ExtManager, psapi_GetProcessImageFileNameA>("GetProcessImageFileNameA", 20, 12),
    row<Kernel32ExtManager, psapi_GetProcessImageFileNameW>("GetProcessImageFileNameW", 21, 12),

    // On Windows 7+ these psapi.dll exports are forwarders to kernel32's
    // K32* functions: bind them to that one implementation so the two export
    // names cannot diverge (the psapi copy used to write the x86
    // PROCESS_MEMORY_COUNTERS layout into x64 callers).
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcessModules>("EnumProcessModules", 5, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcessModulesEx>("EnumProcessModulesEx", 6, 20),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32EnumProcesses>("EnumProcesses", 7, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleBaseNameA>("GetModuleBaseNameA", 14, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleBaseNameW>("GetModuleBaseNameW", 15, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleFileNameExA>("GetModuleFileNameExA", 16, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleFileNameExW>("GetModuleFileNameExW", 17, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetModuleInformation>("GetModuleInformation", 18, 16),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetProcessMemoryInfo>("GetProcessMemoryInfo", 22, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32GetPerformanceInfo>("GetPerformanceInfo", 19, 8),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32QueryWorkingSet>("QueryWorkingSet", 26, 12),
    row<Kernel32ExtManager, &Kernel32ExtManager::impl_K32QueryWorkingSetEx>("QueryWorkingSetEx", 27, 12),
    row<Kernel32ExtManager, psapi_EnumPageFilesW>("EnumPageFilesW", 4, 8),
    row<Kernel32ExtManager, psapi_EnumPageFilesA>("EnumPageFilesA", 3, 8),
};

}  // namespace

DllExports create_psapi_thunks(PsapiManager& mgr, Kernel32ExtManager& k32) {
    DllExports exports;
    exports.entries.reserve(12);
    append_rows(exports, kPsapiMappedFileExports, mgr);
    append_rows(exports, kPsapiK32Exports, k32);
    return exports;
}

} // namespace vitreo::winapi::psapi
