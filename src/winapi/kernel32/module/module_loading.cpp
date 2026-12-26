// SPDX-License-Identifier: LGPL-2.1-only

/// @file module_loading.cpp
/// @brief LoadLibraryExA/W, GetModuleHandleExA/W and FreeLibraryAndExitThread.
///
/// The Kernel32ExtManager exports for these, and FileOpsManager's
/// LoadLibraryExW, over ModuleManager.

#include "winapi/kernel32/kernel32_ext.hpp"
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
#include "core/base/diag_switches.hpp"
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
#include "winapi/kernel32/filesystem/file_ops.hpp"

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
// Module Loading
// =============================================================================

void Kernel32ExtManager::impl_LoadLibraryExA(Marshaler& m) {
    // HMODULE LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
    GuestAddr name_ptr = m.arg_ptr(0);
    (void)m.arg(1); // hFile (reserved)
    (void)m.arg(2); // dwFlags

    if (name_ptr == 0 || m_module_manager == nullptr) {
        m.set_return(0);
        return;
    }

    // Read ASCII name
    std::string name;
    for (u32 i = 0; i < 260; ++i) {
        auto r = m_memory.read_u8(name_ptr + i);
        if (r.is_err() || r.value() == 0) break;
        name.push_back(static_cast<char>(r.value()));
    }

    if (name.empty()) {
        m.set_return(0);
        return;
    }

    GuestAddr base = m_module_manager->load_library(name);
    VITREO_TRACE( "[kernel32_ext] LoadLibraryExA(\"%s\") -> 0x%08llx\n",
                 name.c_str(), static_cast<unsigned long long>(base));
    m.set_return(base);
}

// Shared body for GetModuleHandleEx{A,W}. HMODULE* is pointer-sized: writing
// only 4 bytes on x64 leaves garbage in the caller's high dword. A later
// GetProcAddress of that value misses.
void Kernel32ExtManager::get_module_handle_ex_common(Marshaler& m, bool wide) {
    constexpr u32 GET_MODULE_HANDLE_EX_FLAG_PIN = 0x01;
    constexpr u32 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT = 0x02;
    constexpr u32 GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS = 0x04;
    constexpr u32 VALID_FLAGS =
        GET_MODULE_HANDLE_EX_FLAG_PIN |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT |
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS;

    u32 flags = static_cast<u32>(m.arg(0));
    GuestAddr name_ptr = m.arg_ptr(1);
    GuestAddr module_out = m.arg_ptr(2);

    // Learn: phModule is a required [out]. Windows fails NULL with
    // ERROR_INVALID_PARAMETER without taking a reference
    // (loader_contract_probe.expected GetModuleHandleExW(..., NULL) → 0 err=57).
    if (module_out == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    const auto write_module = [&](GuestAddr base) {
        if (m.cpu_is_64bit()) (void)m_memory.write_u64(module_out, base);
        else                  (void)m_memory.write_u32(module_out, static_cast<u32>(base));
    };

    if ((flags & ~VALID_FLAGS) != 0 ||
        ((flags & GET_MODULE_HANDLE_EX_FLAG_PIN) != 0 &&
         (flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) != 0)) {
        write_module(0);
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    if (m_module_manager == nullptr) {
        write_module(0);
        set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
        m.set_return(0);
        return;
    }

    GuestAddr base = 0;
    if ((flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) != 0) {
        // With FROM_ADDRESS, lpModuleName is an address inside the module.
        auto hit = m_module_manager->module_for_address(name_ptr);
        if (hit.info != nullptr) {
            base = hit.info->base_address;
        }
    } else {
        std::string name;
        if (name_ptr != 0) {
            if (wide) {
                auto wide_name = m.read_wide_string(name_ptr, 260);
                if (wide_name.is_ok()) name = std::move(wide_name.value());
            } else {
                for (u32 i = 0; i < 260; ++i) {
                    auto r = m_memory.read_u8(name_ptr + i);
                    if (r.is_err() || r.value() == 0) break;
                    name.push_back(static_cast<char>(r.value()));
                }
            }
        }
        base = m_module_manager->get_module_handle(name);
    }

    if (base != 0 &&
        (flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT) == 0 &&
        !m_module_manager->acquire_module_reference(
            base, (flags & GET_MODULE_HANDLE_EX_FLAG_PIN) != 0)) {
        base = 0;
    }

    write_module(base);
    if (base == 0) set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
    m.set_return(base != 0 ? 1u : 0u);
}

void Kernel32ExtManager::impl_GetModuleHandleExA(Marshaler& m) {
    // BOOL GetModuleHandleExA(DWORD dwFlags, LPCSTR lpModuleName, HMODULE* phModule)
    get_module_handle_ex_common(m, /*wide=*/false);
}

void Kernel32ExtManager::impl_GetModuleHandleExW(Marshaler& m) {
    // BOOL GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE* phModule)
    get_module_handle_ex_common(m, /*wide=*/true);
}

void Kernel32ExtManager::impl_FreeLibraryAndExitThread(Marshaler& m) {
    // BOOL FreeLibraryAndExitThread(HMODULE hLibModule, DWORD dwExitCode)
    // Decrements the module refcount then ExitThread -- never returns.
    const GuestAddr module = m.arg_ptr(0);
    const u32 exit_code = static_cast<u32>(m.arg(1));
    if (m_module_manager != nullptr && module != 0) {
        (void)m_module_manager->free_library(module);
    }
    if (m_thread_manager != nullptr) {
        VITREO_TRACE(
            "[k32ext] FreeLibraryAndExitThread(module=0x%llx exit=%u)\n",
            static_cast<unsigned long long>(module), exit_code);
        m_thread_manager->exit_current_thread_noreturn(m, exit_code);
        return;
    }
    VITREO_TRACE(
        "[k32ext] FreeLibraryAndExitThread(module=0x%llx exit=%u) -> "
        "no ThreadManager; cannot stop guest thread\n",
        static_cast<unsigned long long>(module), exit_code);
}

// VITREO_LOG_LOADLIB=1: report the guest return address of a dynamic load.
// Full-path loads arrive here rather than through LoadLibraryA/W, so the
// caller of an explicit-path load is only visible from this entry point.
static void log_loadlibex_caller(Marshaler& m, const std::string& what) {
    static const bool on = switches::diag::log_loadlib.enabled();
    if (!on || !m.has_cpu()) return;
    const GuestAddr sp = static_cast<GuestAddr>(m.cpu()->sp());
    u64 caller = 0;
    if (m.cpu_is_64bit()) {
        auto r = m.read_u64(sp);
        if (r.is_ok()) caller = r.value();
    } else {
        auto r = m.read_u32(sp);
        if (r.is_ok()) caller = r.value();
    }
    fprintf(stderr, "[file] LoadLibraryEx caller ret=0x%llx for \"%s\"\n",
            static_cast<unsigned long long>(caller), what.c_str());
}

void FileOpsManager::impl_LoadLibraryExW(Marshaler& m) {
    // HMODULE LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
    const GuestAddr name_ptr = m.arg_ptr(0);
    const u64 h_file = m.arg(1); // reserved, must be NULL
    u32 flags = static_cast<u32>(m.arg(2));

    constexpr u32 LOAD_LIBRARY_AS_DATAFILE           = 0x00000002;
    constexpr u32 LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE = 0x00000040;
    constexpr u32 LOAD_LIBRARY_AS_IMAGE_RESOURCE     = 0x00000020;

    if (name_ptr == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    auto name_res = m.read_wide_string(name_ptr);
    if (name_res.is_err() || name_res.value().empty()) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }
    // Learn: hFile is reserved and must be NULL.
    if (h_file != 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0u);
        return;
    }

    std::string name_str = name_res.value();
    log_loadlibex_caller(m, name_str);

    if (flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE |
                 LOAD_LIBRARY_AS_IMAGE_RESOURCE)) {
        if (m_modules == nullptr) {
            set_last_error(error_codes::ERROR_MOD_NOT_FOUND);
            m.set_return(0u);
            return;
        }
        GuestAddr handle = m_modules->load_as_data_file(name_str, flags);
        VITREO_TRACE("[file] LoadLibraryExW(\"%s\", flags=0x%x) → data-file 0x%llx\n",
                     name_str.c_str(), flags,
                     static_cast<unsigned long long>(handle));
        m.set_return(handle);
        return;
    }

    if (m_modules) {
        GuestAddr base = m_modules->load_library(name_str, flags);
        static const bool log_loadlib_on = switches::diag::log_loadlib.enabled();
        if (log_loadlib_on) {
            fprintf(stderr,
                    "[file] LoadLibraryEx result base=0x%llx gle=%u for \"%s\"\n",
                    static_cast<unsigned long long>(base),
                    static_cast<unsigned>(get_last_error()),
                    name_str.c_str());
        }
        if (base != 0) {
            VITREO_TRACE( "[file] LoadLibraryExW(\"%s\") → 0x%llx\n",
                         name_str.c_str(),
                         static_cast<unsigned long long>(base));
            m.set_return(base);
            return;
        }
    }

    // DLL not found -- return NULL (correct Win32 behavior)
    VITREO_TRACE( "[file] LoadLibraryExW(\"%s\"): not found → NULL\n",
                 name_str.c_str());
    m.set_return(0u);
}

} // namespace vitreo::winapi::kernel32
